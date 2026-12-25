// The files LightShadowCache is made of (LightShadowScene.h, LightShadowFlow.h, LightShadowRecord.h) on a game made of plain memory: objects
// laid out as in SkyrimSE.exe 1.5.97, their virtual functions, the engine's walk (Process1, OnVisible, 1412CA110), its choice of what casts
// (1412C7220) and its draws (141307160), and maps that are arrays. The engine side here is written from the disassembly, not from the files
// under test, and reads the memory itself.
//  1  every field that decides about the walk, the draw or the image, changed one at a time, for each kind of shape: the light's map in that
//     very frame, and the marks, are as if drawn from scratch
//  2  long random sequences with three lights, some of the changes made by "another thread" inside a frame, most with things that never stop
//     among things that stand still, below the same nodes; memory that is freed is filled with rubbish and used again
//  3  what can never be still is told apart, with the reason; a fade node that is not there any more is not touched
//  4  the self-check: passes; finds what nobody reports, a wrong copy, a wrong join; does not pass when nothing was drawn; is not held up by a
//     light that changes all the time; does not blame a change of another thread
//  5  the reasons for the game's way; kept maps of another size are made anew; one light at a time begins
//  6  lights are pinned while the engine frees some and puts others at their addresses in the same frame
//  7  cells with rooms, where the engine starts each walk from a list it makes for the light and the frame: the kept maps are in use there, and
//     right, when entries come again, hang below one another, are hidden, come and go, when there is no entry, when a door opens, when the camera
//     moves by a fire, when another cell is loaded; what a light sees through the doors is told by what the engine reads of it alone. (1 and 2 run
//     in such cells too.)
// In every frame of all of them: invariant 1 (CheckFrame: a shape that may be still, with nothing changed about it or the nodes above it for a
// second, is in the kept map and not drawn), and invariant 3 (Frame: every inconsistency is counted and logged in the frame it shows, and as
// long as there is one, nothing says that there is no difference).
// With any argument: how long the comparison takes, for one light and for four in a cell with rooms.
// Build (x64 Native Tools prompt, in the repo): cl /std:c++20 /EHsc /O2 /W4 /WX /nologo /I src tools\light_shadow_engine_test.cpp && light_shadow_engine_test.exe
#define NOMINMAX
#include "Utils/LightShadowFlow.h"
#include "Utils/LightShadowScene.h"
#include "Utils/LightShadowSteady.h"

#include <chrono>
#include <cstdio>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <unordered_map>

namespace
{
	using namespace LightShadow;

	int g_failures = 0;
	std::map<std::string, int> g_failed;
	void Check(bool a_ok, const std::string& a_what)
	{
		if (!a_ok && ++g_failures && ++g_failed[a_what] == 1 && g_failed.size() <= 40)
			std::printf("FAIL %s\n", a_what.c_str());
	}

	// ---- D3D objects -------------------------------------------------------------------------------------------------------------------------

	template <class Interface, class Desc>
	struct Resource : Interface
	{
		Desc desc{};
		ULONG references = 1;
		int version = 0;  // what is in it
		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
		ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
		ULONG STDMETHODCALLTYPE Release() override { return --references; }
		void STDMETHODCALLTYPE GetDevice(ID3D11Device**) override {}
		HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_FAIL; }
		HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_FAIL; }
		HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_FAIL; }
		void STDMETHODCALLTYPE GetType(D3D11_RESOURCE_DIMENSION*) override {}
		void STDMETHODCALLTYPE SetEvictionPriority(UINT) override {}
		UINT STDMETHODCALLTYPE GetEvictionPriority() override { return 0; }
		void STDMETHODCALLTYPE GetDesc(Desc* a_desc) override { *a_desc = desc; }
	};
	using Buffer = Resource<ID3D11Buffer, D3D11_BUFFER_DESC>;
	using Texture = Resource<ID3D11Texture2D, D3D11_TEXTURE2D_DESC>;

	// ---- objects in memory --------------------------------------------------------------------------------------------------------------------

	const void* Self(const void* a_object) { return a_object; }
	const void* Null(const void*) { return nullptr; }

	const void* g_rttiBase[2] = { "NiObject", nullptr };
	const void* g_rttiShader[2] = { "BSShaderProperty", g_rttiBase };
	const void* g_rttiLighting[2] = { "BSLightingShaderProperty", g_rttiShader };
	const void* g_rttiEffect[2] = { "BSEffectShaderProperty", g_rttiShader };
	const void* Lighting(const void*) { return g_rttiLighting; }
	const void* Effect(const void*) { return g_rttiEffect; }

	/// Vtables: NiObject's casts at 2 to 7, OnVisible at 0x34 (a number here: the walk below knows what it stands for).
	enum WalkKind : std::uintptr_t
	{
		kChildren = 0x1000,
		kSwitch,
		kFade,
		kRoom,
		kCellRoom,
		kBsp,
		kBillboardWalk,
		kDecal,
		kShapeWalk,
		kSegments,
		kMeshLod,
		kLodParts,
		kStrange
	};
	using Function = const void* (*)(const void*);
	struct Table
	{
		std::uintptr_t slots[0x36]{};
		Table(WalkKind a_walk, std::initializer_list<int> a_casts, Function a_rtti = Null)
		{
			for (auto& slot : slots)
				slot = reinterpret_cast<std::uintptr_t>(static_cast<Function>(Null));
			for (const int cast : a_casts)
				slots[cast] = reinterpret_cast<std::uintptr_t>(static_cast<Function>(Self));
			slots[2] = reinterpret_cast<std::uintptr_t>(a_rtti);
			slots[0x34] = a_walk;
		}
	};
	const Table g_node(kChildren, { 3 }), g_switch(kSwitch, { 3, 4 }), g_fade(kFade, { 3, 5 }), g_room(kRoom, { 3, 6 }), g_cellRoom(kCellRoom, { 3, 6 }), g_bsp(kBsp, { 3 }), g_billboard(kBillboardWalk, { 3 }),
		g_decal(kDecal, { 3 }), g_strange(kStrange, { 3 });
	const Table g_shape(kShapeWalk, { 7 }), g_segments(kSegments, { 7 }), g_meshLod(kMeshLod, { 7 }), g_lodParts(kLodParts, { 7 }), g_strangeShape(kStrange, { 7 });
	const Table g_lighting(kChildren, {}, Lighting), g_effect(kChildren, {}, Effect);

	template <class T>
	void Put(void* a_base, std::size_t a_offset, const T& a_value)
	{
		std::memcpy(static_cast<std::uint8_t*>(a_base) + a_offset, &a_value, sizeof(T));
	}
	template <class T>
	T Get(const void* a_base, std::size_t a_offset)
	{
		T value;
		std::memcpy(&value, static_cast<const std::uint8_t*>(a_base) + a_offset, sizeof(T));
		return value;
	}
	using Memory = std::uint8_t;
	constexpr std::size_t kVertices = 40;

	std::map<const void*, std::vector<const void*>> g_effects;  // a decal node's own list
	const void* g_unseen = nullptr;                              // a shape the engine leaves out for a reason nobody has read
	const void* g_undrawn = nullptr;                             // one it lights and makes no draw of, the same way
	const void* g_closed = nullptr;                              // a node it does not go on below, the same way
	const void* g_stranger = nullptr;                            // what the root hands over besides its children
	const void* g_root = nullptr;                                // the root that does
	const void* g_intruder = nullptr;                            // what a walk comes to besides what it was to start from
	bool g_turned = false;                                       // which side of a BSP node the camera is on
	bool g_preprocess = false;                                   // the light's walk asks for the pre-processed answer
	bool g_grows = true;                                         // what is written over a mesh is larger than it, and the engine's copy is the old one
	bool g_images = true;                                        // draws leave something in the maps (not while only the time is of interest)

	struct Heap
	{
		std::vector<std::unique_ptr<std::uint64_t[]>> blocks;  // never freed while the world lives
		std::vector<std::unique_ptr<Buffer>> buffers;
		std::vector<std::unique_ptr<Texture>> textures;
		Memory* New(std::size_t a_size)
		{
			blocks.push_back(std::make_unique<std::uint64_t[]>(a_size / 8 + 2));
			return reinterpret_cast<Memory*>(blocks.back().get());
		}
		Buffer* NewBuffer()
		{
			buffers.push_back(std::make_unique<Buffer>());
			return buffers.back().get();
		}
		Texture* NewTexture()
		{
			textures.push_back(std::make_unique<Texture>());
			return textures.back().get();
		}
	};

	struct World
	{
		std::mt19937 rng;
		Heap heap;
		Memory* root = nullptr;
		std::vector<Memory*> nodes, shapes;
		std::vector<Memory*> homes;                         // where things are attached
		std::vector<const void*> written;                      // what the engine wrote down for the lights and the frame; empty: they start from the root
		std::set<const void*> volumes;                         // the rooms and shared nodes a portal-strict light sees through the doors
		std::map<const void*, std::vector<Memory*>> lists;  // the arrays behind the nodes' children

		explicit World(unsigned a_seed) :
			rng(a_seed) {}
		World(World&&) = default;
		~World()
		{
			for (const auto* node : nodes)
				g_effects.erase(node);
		}
		float F(float a, float b) { return std::uniform_real_distribution<float>(a, b)(rng); }
		int I(int a_count) { return static_cast<int>(rng() % static_cast<unsigned>(a_count)); }

		Memory* Object(const Table& a_table, std::size_t a_size, const char* a_name)
		{
			auto*& free = a_size == 0x200 ? freeShape : freeNode;
			auto* object = free ? std::exchange(free, nullptr) : heap.New(a_size);
			if (Get<std::uint8_t>(object, 0) == 0xDD)
				std::memset(object, 0, a_size);
			Put(object, 0x00, static_cast<const void*>(&a_table));
			Put(object, 0x10, a_name);
			Put(object, 0xF4, std::uint32_t{ 0x0A });
			return object;
		}
		Memory *freeShape = nullptr, *freeNode = nullptr;  // the last ones freed: used again by the next
		/// A detached thing with all below it: whoever looks into it from now on follows pointers to nowhere.
		void Free(Memory* a_object)
		{
			const bool shape = std::find(shapes.begin(), shapes.end(), a_object) != shapes.end();
			for (auto* kid : std::exchange(lists[a_object], {}))
				if (kid)
					Free(kid);
			lists.erase(a_object);
			g_effects.erase(a_object);
			std::erase(shapes, a_object);
			std::erase(nodes, a_object);
			std::erase_if(habits, [a_object](const Habit& h) { return h.thing == a_object; });
			for (auto& habit : habits)
				if (habit.part == a_object)
					habit.part = nullptr;
			if (shape)
				for (const std::size_t part : { std::size_t{ 0x120 }, std::size_t{ 0x128 }, std::size_t{ 0x138 } })
					if (auto* memory = Get<Memory*>(a_object, part))
						std::memset(memory, 0xDD, 0x30);
			std::memset(a_object, 0xDD, shape ? 0x200 : 0x188);
			(shape ? freeShape : freeNode) = a_object;
		}
		Memory* Node(const Table& a_table = g_node)
		{
			auto* node = Object(a_table, 0x188, "node");
			if (&a_table == &g_fade) {
				Put(node, 0x100, 1.0f), Put(node, 0x130, 1.0f);
				Put(node, 0x152, std::uint8_t{ 1 });
			} else if (&a_table == &g_switch) {
				auto* revisions = heap.New(64);
				Put(node, 0x140, revisions);
			} else if (&a_table == &g_room || &a_table == &g_cellRoom) {
				auto* bound = heap.New(0x20);
				auto* box = heap.New(0x48);
				Put(box, 0x1C, I(2) ? -1.0f : 1.0f);
				Put(bound, 0x18, box);
				Put(node, 0x128, bound);
				Put(node, 0x130, &a_table == &g_room ? I(3) : 3);
			}
			nodes.push_back(node);
			return node;
		}
		void Attach(Memory* a_parent, Memory* a_kid)
		{
			auto& list = lists[a_parent];
			list.push_back(a_kid);
			Relist(a_parent);
			Put(a_kid, 0x30, a_parent);
		}
		void Relist(Memory* a_parent)
		{
			auto& list = lists[a_parent];
			Put(a_parent, 0x118, list.empty() ? nullptr : list.data());
			Put(a_parent, 0x122, static_cast<std::uint16_t>(list.size()));
			Put(a_parent, 0x124, static_cast<std::uint16_t>(std::count_if(list.begin(), list.end(), [](const auto* k) { return k != nullptr; })));
		}
		void Detach(Memory* a_kid)
		{
			auto* parent = Get<Memory*>(a_kid, 0x30);
			if (!parent)
				return;
			for (auto& slot : lists[parent])
				if (slot == a_kid)
					slot = nullptr;
			Relist(parent);
			Put(a_kid, 0x30, static_cast<Memory*>(nullptr));
		}
		/// Vertices around the origin.
		Memory* Mesh(float a_radius)
		{
			auto* mesh = heap.New(0x30);
			Put(mesh, 0x00, heap.NewBuffer());
			Put(mesh, 0x08, heap.NewBuffer());
			Put(mesh, 0x10, std::uint64_t{ 6 | 1ull << 44 });
			auto* vertices = heap.New(kVertices * 24);
			for (std::size_t i = 0; i < kVertices; ++i)
				Put(vertices, i * 24, std::array<float, 3>{ F(-0.57f, 0.57f) * a_radius, F(-0.57f, 0.57f) * a_radius, F(-0.57f, 0.57f) * a_radius });
			Put(mesh, 0x20, vertices);
			return mesh;
		}
		Memory* Shape(int a_type, float x, float y, float z, Memory* a_fade)
		{
			const Table& table = a_type == 5 ? g_meshLod : a_type == 6 ? g_lodParts : a_type == 8 ? g_segments : g_shape;
			auto* shape = Object(table, 0x200, "shape");
			const float r = F(1.0f, 8.0f);
			const float world[13] = { 1, 0, 0, 0, 1, 0, 0, 0, 1, x, y, z, 1 };
			Put(shape, 0x7C, world);
			Put(shape, 0xE4, Sphere{ x, y, z, r });
			Put(shape, 0x150, static_cast<std::uint8_t>(a_type));
			Put(shape, 0x148, std::uint64_t{ 0x3B00007650408 });
			Put(shape, 0x158, static_cast<std::uint32_t>(100 + I(900)));
			Put(shape, 0x15A, std::uint16_t{ kVertices });
			Put(shape, 0x138, Mesh(I(4) == 0 ? r * F(1.0f, 3.0f) : r));  // some reach out of the bound
			auto* material = heap.New(0xA0);
			const float uv[8] = { 0, 0, 0, 0, 1, 1, 1, 1 };
			Put(material, 0x0C, uv);
			Put(material, 0x70, 3);
			Put(material, 0x80, 1.0f);
			auto* texture = heap.New(0x60);
			auto* data = heap.New(0x28);
			Put(data, 0x00, heap.NewTexture());
			Put(texture, 0x48, data);
			Put(material, 0x48, texture);
			auto* property = heap.New(0x160);
			Put(property, 0x00, static_cast<const void*>(&g_lighting));
			Put(property, 0x38, std::uint64_t{ 0x8000308000 & ~0x8004ull });
			Put(property, 0x60, a_fade);
			Put(property, 0x70, heap.New(0x28));
			Put(property, 0x78, material);
			Put(shape, 0x128, property);
			if (I(3) == 0)
				Put(property, 0x68, heap.New(0x40));  // an effect without a texture: it casts
			if (I(3) == 0)
				Put(shape, 0xF4, std::uint32_t{ 0x0A | 1u << 12 | 1u << 20 });
			if (I(3) == 0)
				Put(shape, 0xF4, Get<std::uint32_t>(shape, 0xF4) | 1u << 27);  // drawn by its fade node's level of detail
			if (I(2)) {
				auto* alpha = heap.New(0x38);
				Put(alpha, 0x30, std::uint32_t{ 0x80 << 16 | 0x200 });
				Put(shape, 0x120, alpha);
			}
			if (a_type == 5)
				for (int i = 0; i < 4; ++i)
					Put(shape, 0x160 + i * 4u, static_cast<std::uint32_t>(10 + I(90)));
			if (a_type == 6)
				for (int i = 0; i < 8; ++i)
					Put(shape, 0x1D8 + i * 4u, static_cast<std::uint32_t>(10 + I(90)));
			if (a_type == 7)
				Put(shape, 0x168, std::uint32_t{ 5 });
			if (a_type == 8) {
				auto* list = heap.New(3 * 0x14);
				for (int i = 0; i < 3; ++i) {
					Put(list, i * 0x14u, static_cast<std::uint32_t>(i * 30));
					Put(list, i * 0x14u + 0x04, std::uint32_t{ 10 });
					Put(list, i * 0x14u + 0x08, std::uint8_t{ 1 });
					Put(list, i * 0x14u + 0x0C, std::uint32_t{ 10 });
					Put(list, i * 0x14u + 0x10, std::uint8_t{ 1 });
				}
				Put(shape, 0x160, list);
				Put(shape, 0x168, std::uint32_t{ 3 });
				Put(shape, 0x16C, std::uint32_t{ 3 });
			}
			shapes.push_back(shape);
			return shape;
		}
		/// A placed thing: fade node, perhaps with a switch, a room or a BSP node in it, and shapes.
		Memory* Thing(int a_type = 0)
		{
			auto* fade = Node(g_fade);
			const float x = F(-70, 70), y = F(-70, 70), z = F(-50, 100);
			for (int i = 1 + I(3); i > 0; --i) {
				static constexpr int types[] = { 3, 3, 3, 5, 6, 7, 8 };
				auto* shape = Shape(a_type ? a_type : types[I(7)], x + F(-6, 6), y + F(-6, 6), z + F(-6, 6), fade);
				auto* at = fade;
				if (const int kind = I(6); kind < 3) {
					at = Node(kind == 0 ? g_switch : kind == 1 ? g_room : g_bsp);
					Attach(fade, at);
				}
				Attach(at, shape);
			}
			if (!a_type)
				Fill(fade, fade, x, y, z, 0);
			return fade;
		}
		/// Nodes of every class below a node, and shapes below them.
		void Fill(Memory* a_node, Memory* a_fade, float x, float y, float z, int a_depth)
		{
			static constexpr const Table* tables[] = { &g_node, &g_switch, &g_room, &g_bsp, &g_fade, &g_decal, &g_billboard, &g_strange };
			while (a_depth < 3 && I(3) == 0) {
				const Table& table = *tables[I(8)];
				auto* node = Node(table);
				auto* fade = &table == &g_fade ? node : a_fade;
				Attach(a_node, node);
				for (int i = 1 + I(3); i > 0; --i) {
					auto* shape = Shape(3, x + F(-6, 6), y + F(-6, 6), z + F(-6, 6), fade);
					Attach(node, shape);
					if (&table == &g_decal)
						g_effects[node].push_back(shape);
				}
				Fill(node, fade, x, y, z, a_depth + 1);
			}
		}
		void Move(Memory* a_object, float x)
		{
			for (const std::size_t offset : { std::size_t{ 0xA0 }, std::size_t{ 0xE4 } })
				Put(a_object, offset, Get<float>(a_object, offset) + x);
			for (auto* kid : lists[a_object])
				if (kid)
					Move(kid, x);
		}
		/// Things that go on for a long time.
		struct Habit
		{
			Memory* thing;
			int kind, period;
			Memory* part = nullptr;
		};
		std::vector<Habit> habits;
		static constexpr int kHabits = 8;
		void AddHabit(int a_kind)
		{
			auto* shape = AnyShape();
			auto* const parent = Get<Memory*>(shape, 0x30);
			auto* thing = a_kind == 0 || a_kind == 4 ? shape : a_kind == 5 ? AnyNode(g_switch) : a_kind == 2 || a_kind == 7 ? AnyNode(g_fade) : I(5) ? parent : homes[I(3)];
			if (thing)
				habits.push_back({ thing, a_kind, 1 + I(40) });
		}
		/// With all bounds right; again after it, but for those of kind 1.
		void Habits(int a_frame)
		{
			for (std::size_t i = 0; i < habits.size(); ++i) {
				const Habit h = habits[i];
				const bool now = a_frame % h.period == 0;
				const auto flip = [&h](std::uint32_t a_bit) { Put(h.thing, 0xF4, Get<std::uint32_t>(h.thing, 0xF4) ^ a_bit); };
				switch (h.kind) {
				case 0: Put(h.thing, 0x80, static_cast<float>(a_frame % 97) * 0.01f); break;
				case 2: if (a_frame % 170 < 60) Move(h.thing, a_frame % 340 < 170 ? 0.1f : -0.1f); break;
				case 3:
					if (now && h.part) {
						Detach(h.part);
						Free(h.part);
					} else if (now) {
						habits[i].part = I(2) ? Thing() : Shape(3, F(-30, 30), F(-30, 30), 40.0f, AnyNode(g_fade));
						Attach(h.thing, habits[i].part);
					}
					break;
				case 4:
				case 7: if (now) flip(1); break;
				case 5: if (now) Put(h.thing, 0x12C, Get<int>(h.thing, 0x12C) ? 0 : -1); break;
				case 6: if (now) flip(1u << 11); break;
				default: break;
				}
			}
			Bounds(root);
			for (const auto& h : habits)
				if (h.kind == 1)
					Put(h.thing, 0xF0, Get<float>(h.thing, 0xF0) + static_cast<float>(a_frame % 5) * 0.7f);
		}
		void Build(int a_things, int a_type = 0)
		{
			root = Node();
			for (int i = 0; i < 3; ++i) {
				homes.push_back(Node(i ? g_node : g_room));
				Put(homes.back(), 0x130, 0);
				Attach(root, homes.back());
			}
			for (int i = 0; i < a_things; ++i)
				Attach(homes[I(3)], Thing(a_type));
			Bounds(root);
		}
		Sphere Bounds(Memory* a_object)
		{
			if (At<std::uintptr_t>(At<const void*>(a_object, 0), 7 * 8) == reinterpret_cast<std::uintptr_t>(static_cast<Function>(Self)))
				return Get<Sphere>(a_object, 0xE4);
			float low[3] = { 1e9f, 1e9f, 1e9f }, high[3] = { -1e9f, -1e9f, -1e9f };
			for (auto* kid : lists[a_object])
				if (kid) {
					const Sphere b = Bounds(kid);
					if (!(b.r > 0.0f))
						continue;
					const float c[3] = { b.x, b.y, b.z };
					for (int k = 0; k < 3; ++k)
						low[k] = std::min(low[k], c[k] - b.r), high[k] = std::max(high[k], c[k] + b.r);
				}
			Sphere bound;
			if (low[0] < high[0]) {
				const float d[3] = { high[0] - low[0], high[1] - low[1], high[2] - low[2] };
				bound = { (low[0] + high[0]) * 0.5f, (low[1] + high[1]) * 0.5f, (low[2] + high[2]) * 0.5f, std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]) * 0.501f };
			}
			Put(a_object, 0xE4, bound);
			return bound;
		}
		bool InScene(const void* a_object) const
		{
			while (const void* parent = Get<const void*>(a_object, 0x30))
				a_object = parent;
			return a_object == root;
		}
		Memory* AnyShape()
		{
			for (;;)
				if (auto* shape = shapes[I(static_cast<int>(shapes.size()))]; InScene(shape))
					return shape;
		}
		Memory* AnyNode(const Table& a_table)
		{
			for (int tries = 0; tries < 400; ++tries)
				if (auto* node = nodes[I(static_cast<int>(nodes.size()))]; node != root && Get<const void*>(node, 0) == &a_table && InScene(node))
					return node;
			return nullptr;
		}
	};

	// ---- the engine --------------------------------------------------------------------------------------------------------------------------

	constexpr int kSize = 64;
	using Image = std::vector<std::uint16_t>;

	struct Light
	{
		const void* id;
		float eye[3];
		float radius;
		int kind;  // 0 spot, 2 omni
		std::uint32_t number;
		bool strict = false;  // sees rooms through their doors only
	};
	bool Reaches(const Light& a_light, const Sphere& a_bound)
	{
		const float p[3] = { a_bound.x - a_light.eye[0], a_bound.y - a_light.eye[1], a_bound.z - a_light.eye[2] };
		if (std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]) > a_light.radius + a_bound.r)
			return false;
		const float s = 0.70710678f;
		return a_light.kind || ((p[2] - p[0]) * s > -a_bound.r && (p[2] + p[0]) * s > -a_bound.r && (p[2] - p[1]) * s > -a_bound.r && (p[2] + p[1]) * s > -a_bound.r);
	}
	// What follows was read again line by line from SkyrimSE.exe 1.5.97 for this unit; the addresses stand at what they say.

	/// 1412C7220 (1412C7335 - 1412C779C) for a light's map: kinds of pass 0xD (spot, 14132D3A1) and 0xF (hemisphere, omni: 14132D988, 14132DB29).
	/// An effect's texture counts for kind 0xC only (1412C745D). A shape without the flag 9 casts unless the setting at 141E0E2E8 is 1; it is 2.
	bool Casts(const void* a_shape)
	{
		const void* property = Get<const void*>(a_shape, 0x128);
		if (Get<const void*>(property, 0) != &g_lighting || a_shape == g_undrawn)
			return false;
		const auto flags = Get<std::uint64_t>(property, 0x38);
		const void* alpha = Get<const void*>(a_shape, 0x120);
		const bool blended = alpha && Get<std::uint16_t>(alpha, 0x30) & 1;
		const bool decal = flags & 0x0C000000 && flags & 1ull << 18;  // 1412C73C1: such a decal casts only if it is blended and has the flag 32
		if (decal && !(flags & 1ull << 32 && blended))
			return false;
		const void* fade = Get<const void*>(property, 0x60);
		return Get<float>(fade, 0x130) * Get<float>(Get<const void*>(property, 0x78), 0x80) >= 1.0f && !(flags & 0x8004) && (decal || !blended);
	}
	/// 141330240 (type 5), 1413308F0 (type 6, for each of its two parts): the sum below the level, or with a_one that level's own number.
	std::uint32_t LodTriangles(const void* a_shape, std::uint32_t a_level, bool a_one, std::uint32_t a_part = 0)
	{
		const bool six = Get<std::uint8_t>(a_shape, 0x150) == 6;
		const auto number = [&](std::uint32_t a_index) { return six ? a_index < 4 ? Get<std::uint32_t>(a_shape, 0x1D8 + (a_part + a_index * 2) * 4) : 0u : a_index < 4 ? Get<std::uint32_t>(a_shape, 0x160 + a_index * 4) : 0u; };
		std::uint32_t sum = a_one ? number(a_level) : 0u;
		for (std::uint32_t i = 0; i < a_level && !a_one; ++i)
			sum += number(i);
		return sum;
	}
	/// 1413302C0, 141330760: whether a shape with levels of detail is handed over.
	bool LodSeen(const void* a_shape, const void* a_fade)
	{
		const std::uint32_t level = Get<std::uint8_t>(a_fade, 0x152) & 0x0F;
		const bool own = (Get<std::uint8_t>(a_fade, 0x153) & 0x70) != 0x20;
		const auto part = [&](std::uint32_t a_part) { return LodTriangles(a_shape, level, false, a_part) || (own && LodTriangles(a_shape, level, true, a_part)); };
		return part(0) && (Get<std::uint8_t>(a_shape, 0x150) != 6 || part(1));
	}

	/// The walk. a_flow answers in front of every object, as in LightShadowCache.cpp's thunks. a_mode is the culling process' (+0x30198): 3, a
	/// portal-strict light's 4 (141305301, 14132E3ED), 1 below a node that lets everything pass.
	template <class Flow>
	void Walk(const World& a_world, const void* a_object, const Light& a_light, Flow* a_flow, std::vector<const void*>& o_shapes, int a_mode)
	{
		typename Flow::Step step;
		if (a_flow)
			step = a_flow->Enter(a_object);
		const auto flags = Get<std::uint32_t>(a_object, 0xF4);
		const bool empty = Get<float>(a_object, 0xF0) == 0.0f && !(flags & 1u << 11);  // nothing in its bound, and not always drawn
		// 140D50C80 (spot), 14132C2B0 (hemisphere, omni).
		bool visible = step.forward && a_object != g_closed;
		if (visible && a_light.kind == 0 && empty)
			visible = false;  // 140D50C92; the other process does not ask (14132C970)
		else if (visible && a_mode != 1) {
			if (g_preprocess && a_light.kind == 0 && a_mode != 4 && flags & 1u << 12)  // 140D50CF2; other lights ignore it (14132E41C)
				visible = (flags & 1u << 20) != 0;
			else if (!(flags & 1u << 11))
				visible = Reaches(a_light, Get<Sphere>(a_object, 0xE4));
		}
		if (visible) {
			const auto* const list = Get<const void* const*>(a_object, 0x118);
			const auto kids = [&](auto&& a_each) {
				for (int i = 0; i < Get<std::uint16_t>(a_object, 0x122); ++i)
					if (list[i])
						a_each(i, list[i]);
			};
			int below = a_mode;
			const auto go = [&](const void* a_kid) {
				if (!(Get<std::uint32_t>(a_kid, 0xF4) & 1))  // 140C57140
					Walk(a_world, a_kid, a_light, a_flow, o_shapes, below);
			};
			const auto hand = [&] {
				if (Get<const void*>(a_object, 0x128) && a_object != g_unseen && (!a_flow || a_flow->Append(a_object)))
					o_shapes.push_back(a_object);
			};
			const void* property = nullptr;
			switch (Get<std::uintptr_t>(Get<const void*>(a_object, 0), 0x34 * 8)) {
			case kSwitch:
				kids([&](int i, const void* a_kid) {
					if (i != Get<int>(a_object, 0x12C))
						return;
					auto* revisions = Get<int*>(a_object, 0x140);
					if (revisions[i] != Get<int>(a_object, 0x134)) {  // the child is brought up to date
						revisions[i] = Get<int>(a_object, 0x134);
						auto bound = Get<Sphere>(a_kid, 0xE4);
						bound.x += 0.5f;
						Put(const_cast<void*>(a_kid), 0xE4, bound);
						Put(const_cast<void*>(a_kid), 0xA0, bound.x);
					}
					go(a_kid);
				});
				break;
			case kFade:  // 14129002C, then 140C58C70
				if (Get<float>(a_object, 0x130) > 0.0f && Get<float>(a_object, 0x100) != 0.0f && !empty)
					kids([&](int, const void* a_kid) { go(a_kid); });
				break;
			case kBsp:  // 140C84692: the first two places, in either order
				for (int n = 0; n < 2; ++n)
					if (const int i = g_turned ? 1 - n : n; i < Get<std::uint16_t>(a_object, 0x122) && list[i])
						go(list[i]);
				break;
			case kChildren:  // 140C58C80
			case kBillboardWalk:
			case kStrange:
				if (Get<std::uint8_t>(a_object, 0x150) && !Get<const void*>(a_object, 0x118)) {
					hand();
					break;
				}
				if (!empty)
					kids([&](int, const void* a_kid) { go(a_kid); });
				if (g_stranger && a_object == g_root)
					go(g_stranger);
				break;
			case kRoom:  // 140D56260: a strict light tests the box (140D562D3); below one of mode 1 everything passes for it (140D5634F)
				if (a_mode != 4 || flags & 1u << 11 || Get<float>(Get<const void*>(Get<const void*>(a_object, 0x128), 0x18), 0x1C) >= 0.0f) {
					if (Get<std::uint32_t>(a_object, 0x130) == 1 && a_mode != 3)
						below = 1;
					kids([&](int, const void* a_kid) { go(a_kid); });
				}
				break;
			case kCellRoom:  // 140D33C70, and a node rooms share, 140D4CFE0: a strict light walks those it has a volume for (140D33CD6, 140D4D038)
				if (a_mode != 4 || a_world.volumes.contains(a_object))
					kids([&](int, const void* a_kid) { go(a_kid); });
				break;
			case kDecal:  // 1401B16D6
				if (Get<float>(a_object, 0xF0) != 0.0f)
					for (const void* effect : g_effects[a_object])
						go(effect);
				break;
			case kShapeWalk:
				hand();
				break;
			case kSegments:
				if (Get<std::uint32_t>(a_object, 0x16C))
					hand();
				break;
			case kMeshLod:
			case kLodParts:
				property = Get<const void*>(a_object, 0x128);
				if (LodSeen(a_object, Get<const void*>(property, 0x60)))
					hand();
				break;
			default:
				Check(false, "the walk knows every class");
			}
		}
		if (a_flow)
			a_flow->Leave(step);
	}

	/// The whole walk (1412D6BB0). The first entry of the list goes through the process' function +0xB8 (140D516D7), as the scene's root does
	/// without a list (1412D6CDF): 140D50F80 and 14132C4B0 hand it to 140C57140, which passes by what is hidden. The other entries go straight
	/// to +0xB0 (140D51718), and nothing asks whether they are hidden: the switch for that is off (request +0x61, 1412D6B7D).
	template <class Flow>
	void WalkAll(const World& a_world, const Light& a_light, Flow* a_flow, std::vector<const void*>& o_shapes)
	{
		const auto from = [&](const void* a_start, bool a_asked) {
			if (!(a_asked && Get<std::uint32_t>(a_start, 0xF4) & 1))
				Walk(a_world, a_start, a_light, a_flow, o_shapes, a_light.strict ? 4 : 3);
		};
		if (a_world.written.empty())
			from(a_world.root, true);
		for (std::size_t i = 0; i < a_world.written.size(); ++i)
			from(a_world.written[i], i == 0);
		if (g_intruder)
			from(g_intruder, false);
	}

	/// A cell with rooms, and what the engine writes down in it for a light (1412BEAE0): each room the light sees, and after it the nodes it
	/// shares with others through its doors (so twice if both are seen); a node that belongs to no room; what is always drawn, wherever it hangs.
	struct Cell
	{
		struct Door
		{
			std::size_t a, b;
			Memory* shared;
		};
		World& world;
		std::vector<Memory*> rooms;
		std::vector<Door> doors;
		Memory* outside;
		std::vector<Memory*> always;
		std::vector<char> seen;
		bool twice = false, backwards = false, none = false, left = false;

		explicit Cell(World& a_world, std::size_t a_rooms = 12, int a_always = 2) :
			world(a_world), rooms(a_world.homes)
		{
			while (rooms.size() < a_rooms) {
				rooms.push_back(world.Node(g_cellRoom));
				Fill(rooms.back());
			}
			seen.assign(rooms.size(), 1);
			for (std::size_t i = 0; i + 1 < rooms.size(); ++i)
				Join(i, i + 1);
			for (std::size_t i = 0; i + 4 < rooms.size(); i += 2)
				Join(i, i + 3);
			outside = world.Node();
			Fill(outside);
			for (int i = 0; i < a_always; ++i)
				Always();
			world.Bounds(world.root);
			Write();
		}
		void Fill(Memory* a_node)
		{
			world.Attach(world.root, a_node);
			for (int i = 0; i < 3; ++i)
				world.Attach(a_node, world.Thing());
		}
		void Join(std::size_t a, std::size_t b)
		{
			doors.push_back({ a, b, world.Node(g_cellRoom) });
			Fill(doors.back().shared);
		}
		void Always()
		{
			if (auto* thing = world.I(3) ? world.AnyNode(g_fade) : world.AnyShape())
				always.push_back(thing);
		}
		void Write()
		{
			if (!std::exchange(left, false))
				world.written.clear();
			else  // not drawn in the last frame: what it was given stays (141305690 lets go of it), and more is added
				std::erase_if(world.written, [this](const void* a_thing) { return !Exists(a_thing); });
			world.volumes.clear();
			for (std::size_t i = 0; i < rooms.size(); ++i)
				if (seen[i])
					world.volumes.insert(rooms[i]);
			for (const auto& door : doors)
				if (seen[door.a] || seen[door.b])
					world.volumes.insert(door.shared);
			if (none)
				return;
			for (std::size_t n = 0; n < rooms.size(); ++n) {
				const std::size_t i = backwards ? rooms.size() - 1 - n : n;
				if (!seen[i])
					continue;
				world.written.push_back(rooms[i]);
				for (const auto& door : doors)
					if (door.a == i || door.b == i)
						world.written.push_back(door.shared);
			}
			if (seen[0])
				world.written.push_back(outside);
			std::erase_if(always, [this](Memory* a_thing) { return !Exists(a_thing) || !world.InScene(a_thing); });
			world.written.insert(world.written.end(), always.begin(), always.end());
			if (std::exchange(twice, false)) {
				const auto once = world.written;
				world.written.insert(world.written.end(), once.begin(), once.end());
			}
		}
		bool Exists(const void* a_thing) const
		{
			return std::find(world.nodes.begin(), world.nodes.end(), a_thing) != world.nodes.end() || std::find(world.shapes.begin(), world.shapes.end(), a_thing) != world.shapes.end();
		}
		static void Flip(const void* a_thing)
		{
			auto* const thing = const_cast<Memory*>(static_cast<const Memory*>(a_thing));
			Put(thing, 0xF4, Get<std::uint32_t>(thing, 0xF4) ^ 1u);
		}
		void Cross(Memory* a_thing)
		{
			world.Detach(a_thing);
			world.Attach(world.I(2) ? doors[static_cast<std::size_t>(world.I(static_cast<int>(doors.size())))].shared : rooms[static_cast<std::size_t>(world.I(static_cast<int>(rooms.size())))], a_thing);
		}
		static constexpr int kChanges = 11;
		void Change(int a_what)
		{
			const auto any = [this](std::size_t a_count) { return static_cast<std::size_t>(world.I(static_cast<int>(a_count))); };
			switch (a_what) {
			case 0: seen[any(seen.size())] ^= 1; break;  // a door
			case 1: twice = true; break;
			case 2: backwards = !backwards; break;
			case 3: none = !none; break;
			case 4: Always(); break;
			case 5: if (!always.empty()) always.erase(always.begin() + static_cast<std::ptrdiff_t>(any(always.size()))); break;
			case 6: Flip(rooms[any(rooms.size())]); break;
			case 9: left = true; break;
			case 10: if (!world.written.empty()) Flip(world.written[world.I(2) ? 0 : any(world.written.size())]); break;
			default:  // somebody goes from a room to the next
				if (auto* thing = world.AnyNode(g_fade); thing && std::find(world.written.begin(), world.written.end(), Get<const void*>(thing, 0x30)) != world.written.end())
					Cross(thing);
				break;
			}
		}
	};

	Map MakeMap(const Light& a_light)
	{
		Map map;
		std::memset(&map, 0, sizeof(map));
		map.count = a_light.kind == 2 ? 2 : 1;
		map.width = map.height = kSize;
		for (std::uint32_t i = 0; i < map.count; ++i) {
			auto& v = map.views[i];
			v.kind = a_light.kind == 0 ? View::Kind::kPerspective : View::Kind::kParaboloid;
			v.side = i ? -1.0f : 1.0f;
			std::copy_n(a_light.eye, 3, v.eye);
			v.matrix[0][0] = v.matrix[1][1] = v.matrix[2][2] = 1.0f;
			v.matrix[3][a_light.kind == 0 ? 2 : 3] = 1.0f;
			v.viewport[1] = i ? kSize / 2.0f : 0.0f;
			v.viewport[2] = kSize;
			v.viewport[3] = map.count == 2 ? kSize / 2.0f : kSize;
		}
		return map;
	}

	/// 141307160 and Utility.hlsl: which texels a shape leaves its depth in depends on every part of memory a draw reads.
	void DrawShape(const void* a_shape, const View& a_view, float a_radius, Image& io_image)
	{
		std::uint64_t seed = 1469598103934665603ull;
		const auto mix = [&seed](const auto& a_value) {
			const auto* bytes = reinterpret_cast<const std::uint8_t*>(&a_value);
			for (std::size_t i = 0; i < sizeof(a_value); ++i)
				seed = (seed ^ bytes[i]) * 1099511628211ull;
		};
		const void* const property = Get<const void*>(a_shape, 0x128);
		const void* const fade = Get<const void*>(property, 0x60);
		const void* const mesh = Get<const void*>(a_shape, 0x138);
		for (const std::size_t offset : { std::size_t{ 0 }, std::size_t{ 8 } }) {
			auto* buffer = Get<Buffer*>(mesh, offset);
			mix(buffer), mix(buffer->version);
		}
		mix(Get<std::array<float, 9>>(a_shape, 0x7C)), mix(Get<float>(a_shape, 0xAC));
		mix(Get<std::uint8_t>(a_shape, 0x109)), mix(Get<std::uint64_t>(a_shape, 0x148));
		mix(Get<std::uint64_t>(property, 0x38)), mix(Get<const void*>(a_shape, 0x130) != nullptr);
		if (const void* alpha = Get<const void*>(a_shape, 0x120); alpha && Get<std::uint16_t>(alpha, 0x30) & 0x200) {
			const void* const material = Get<const void*>(property, 0x78);
			mix(Get<std::uint8_t>(alpha, 0x32));
			mix(Get<std::array<float, 8>>(material, 0x0C)), mix(Get<int>(material, 0x70));
			auto* const texture = Get<Texture*>(Get<const void*>(Get<const void*>(material, 0x48), 0x48), 0x00);
			mix(texture), mix(texture->version);
		}
		if (Get<std::uint32_t>(a_shape, 0xF4) & 1u << 27)
			mix(static_cast<std::uint8_t>(Get<std::uint8_t>(fade, 0x152) & 0x0F)), mix(static_cast<std::uint8_t>(Get<std::uint8_t>(fade, 0x153) & 0x80));  // 1412C72A4, 1412C72B5
		switch (Get<std::uint8_t>(a_shape, 0x150)) {
		case 5:
		case 6:
			mix(LodTriangles(a_shape, Get<std::uint32_t>(a_shape, 0xF4) & 1u << 27 ? Get<std::uint8_t>(fade, 0x152) & 0x0Fu : 3u, false));  // 1412C7288: else level 3
			break;
		case 8:
			for (std::uint32_t i = 0; i < Get<std::uint32_t>(a_shape, 0x168); ++i) {
				const auto* segment = Get<const std::uint8_t*>(a_shape, 0x160) + i * std::size_t{ 0x14 };
				if (Get<std::uint8_t>(segment, 0x10))
					mix(Get<std::uint32_t>(segment, 0)), mix(Get<std::uint32_t>(segment, 0x0C));
			}
			break;
		default:
			mix(Get<std::uint16_t>(a_shape, 0x158));
		}
		const auto turn = Get<std::array<float, 9>>(a_shape, 0x7C);
		const auto position = Get<std::array<float, 3>>(a_shape, 0xA0);
		const float size = Get<float>(a_shape, 0xAC) * (g_grows ? 1.0f + 0.5f * static_cast<float>(Get<Buffer*>(mesh, 0)->version % 4) : 1.0f);
		for (std::size_t i = 0; i < kVertices; ++i) {
			if ((seed = seed * 6364136223846793005ull + 1442695040888963407ull) >> 62 == 0)
				continue;  // the rest of the look: which of the points are there
			const auto v = Get<std::array<float, 3>>(Get<const void*>(mesh, 0x20), i * 24);
			float w[3];
			for (std::size_t k = 0; k < 3; ++k)
				w[k] = (turn[k * 3] * v[0] + turn[k * 3 + 1] * v[1] + turn[k * 3 + 2] * v[2]) * size + position[k] - a_view.eye[k];
			const float length = std::sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
			float x, y;
			if (a_view.kind == View::Kind::kPerspective) {
				if (w[2] <= 0.01f)
					continue;
				x = w[0] / w[2], y = w[1] / w[2];
			} else {
				if (w[2] * a_view.side < 0.0f)
					continue;
				x = w[0] / length / (w[2] / length + a_view.side), y = w[1] / length / (w[2] / length + a_view.side);
			}
			if (std::abs(x) >= 1.0f || std::abs(y) >= 1.0f || length > a_radius)
				continue;
			const int ix = static_cast<int>(a_view.viewport[0] + (x * 0.5f + 0.5f) * a_view.viewport[2]), iy = static_cast<int>(a_view.viewport[1] + (0.5f - y * 0.5f) * a_view.viewport[3]);
			auto& texel = io_image[static_cast<std::size_t>(std::min(iy, kSize - 1)) * kSize + std::min(ix, kSize - 1)];
			texel = std::min(texel, static_cast<std::uint16_t>(length / a_radius * 65534.0f));
		}
	}

	// ---- maps that are arrays: MapGpu's functions ---------------------------------------------------------------------------------------------

	struct SoftGpu
	{
		struct Map
		{
			Image image;
			int size;
		};
		struct Counts
		{
			std::uint32_t differ = 0;
			Rect where;
			std::uint32_t drawn = 0, inSlice = 0;
		};
		enum Counting
		{
			kRound,
			kJoins
		};
		Image slices[4];
		int size = kSize;
		bool noMemory = false;
		// faults
		int copyOffset = 0;
		bool noJoin = false, noDraws = false, noProbes = false, lost = false;

		const Map* target = nullptr;  // where the next draw goes; null: the slice
		Counts counts[2];
		int waiting[2]{};
		int made = 0;

		static Image Blank() { return Image(kSize * kSize, 0xFFFF); }
		int Width() const { return kSize; }
		int Height() const { return kSize; }
		std::unique_ptr<Map> Make()
		{
			if (noMemory)
				return nullptr;
			++made;
			return std::make_unique<Map>(Map{ Image(kSize * kSize, 0x1234), size });
		}
		bool Fits(const Map& a_map) const { return a_map.size == size; }
		void Clear(Map& a_map)
		{
			Check(Fits(a_map), "a map of another size is not used");
			a_map.image = Blank();
		}
		void ClearParts(Map& a_map, const std::vector<Rect>& a_parts)
		{
			for (const auto& r : a_parts)
				for (int y = r.y0; y < r.y1; ++y)
					std::fill_n(a_map.image.begin() + y * kSize + r.x0, r.x1 - r.x0, std::uint16_t{ 0xFFFF });
		}
		void CopyToSlice(const Map& a_map, std::uint32_t a_slice) { slices[(a_slice + copyOffset) % 4] = a_map.image; }
		void Join(const Map& a_map, std::uint32_t a_slice, const float (&a_viewport)[4])
		{
			for (int y = static_cast<int>(a_viewport[1]); y < static_cast<int>(a_viewport[1] + a_viewport[3]) && !noJoin; ++y)
				for (int x = 0; x < kSize; ++x) {
					auto& texel = slices[a_slice][static_cast<std::size_t>(y * kSize + x)];
					texel = std::min(texel, a_map.image[static_cast<std::size_t>(y * kSize + x)]);
				}
		}
		void SendDraw(const Map* a_map) { target = a_map; }
		void EndDraws() { target = nullptr; }
		std::uint32_t Tiles() const { return 4; }
		bool BeginCount(Counting a_which)
		{
			counts[a_which] = {};
			return true;
		}
		template <class Each>
		static void Tile(std::uint32_t a_tile, const Each& a_each)
		{
			for (std::size_t i = a_tile * kSize * kSize / 4; i < (a_tile + 1) * kSize * kSize / 4; ++i)
				a_each(i);
		}
		void CountMaps(Counting a_which, const Map& a_kept, const Map& a_redrawn, std::uint32_t a_tile)
		{
			auto& c = counts[a_which];
			Tile(a_tile, [&](std::size_t i) {
				c.drawn += a_redrawn.image[i] != 0xFFFF;
				if (a_kept.image[i] == a_redrawn.image[i])
					return;
				const int x = static_cast<int>(i) % kSize, y = static_cast<int>(i) / kSize;
				c.where = c.differ++ ? Rect{ std::min(c.where.x0, x), std::min(c.where.y0, y), std::max(c.where.x1, x + 1), std::max(c.where.y1, y + 1) } : Rect{ x, y, x + 1, y + 1 };
			});
		}
		void CountSlice(Counting a_which, const Map& a_kept, std::uint32_t a_slice, bool a_joined, std::uint32_t a_tile)
		{
			Tile(a_tile, [&](std::size_t i) { counts[a_which].inSlice += a_joined ? slices[a_slice][i] > a_kept.image[i] : slices[a_slice][i] != a_kept.image[i]; });
		}
		void EndCount(Counting a_which) { waiting[a_which] = 2; }
		bool ReadCount(Counting a_which, std::optional<Counts>& o_counts)
		{
			if (waiting[a_which]-- > 0)
				return false;
			if (lost)
				o_counts.reset();
			else
				o_counts = counts[a_which];
			return true;
		}
	};

	// ---- a frame -----------------------------------------------------------------------------------------------------------------------------

	struct Key
	{
		float eye[3];
		float radius;
		int kind;
		std::uint64_t rooms;
	};
	struct Nothing
	{};
	using Lights = Flow<EngineScene, Key, SoftGpu, Nothing>;
	Lights::LightId IdOf(const Light& a_light) { return static_cast<Lights::LightId>(reinterpret_cast<std::uintptr_t>(a_light.id)); }

	std::uint32_t Voided(const Lights::Stats& a_stats)
	{
		std::uint32_t sum = 0;
		for (const auto count : a_stats.voided)
			sum += count;
		return sum;
	}

	/// All memory that says how a shape looks and whether a walk that comes to its root comes to it, but for the nodes' bounds and lists. 0: never still.
	/// a_world: whose list says which of them are walked to hidden or not.
	std::uint64_t StillHash(const World& a_world, const void* a_shape)
	{
		const auto flags = [&a_world](const void* a_object) {
			const bool listed = std::find(a_world.written.begin(), a_world.written.end(), a_object) != a_world.written.end();
			return Get<std::uint32_t>(a_object, 0xF4) & ~(listed ? 1u : 0u);
		};
		std::uint64_t hash = 1469598103934665603ull;
		const auto mix = [&hash](const void* a_base, std::size_t a_from, std::size_t a_to) {
			for (std::size_t at = a_from; a_base && at < a_to; at += 4)
				hash = (hash ^ Get<std::uint32_t>(a_base, at)) * 1099511628211ull, hash ^= hash >> 31;
		};
		const auto type = Get<std::uint8_t>(a_shape, 0x150);
		const void* const property = Get<const void*>(a_shape, 0x128);
		if ((type != 3 && (type < 5 || type > 8)) || Get<const void*>(a_shape, 0x130) || Get<const void*>(a_shape, 0) == &g_strangeShape ||
			Get<std::uint64_t>(property, 0x38) & (1ull << 1 | 1ull << 33 | 1ull << 45 | 1ull << 61))
			return 0;
		const std::uint32_t own = flags(a_shape);
		mix(&own, 0, 4), mix(a_shape, 0, 8), mix(a_shape, 0x30, 0xF4), mix(a_shape, 0xF8, 0x200), mix(property, 0, 8), mix(property, 0x30, 0xA0);
		mix(Get<const void*>(property, 0x78), 0x08, 0xA0), mix(Get<const void*>(a_shape, 0x120), 0x30, 0x38), mix(Get<const void*>(property, 0x68), 0x20, 0x28);
		const void* const mesh = Get<const void*>(a_shape, 0x138);
		const void* const data = Get<const void*>(Get<const void*>(Get<const void*>(property, 0x78), 0x48), 0x48);
		mix(mesh, 0, 0x28), mix(data, 0, 8);
		mix(&Get<Buffer*>(mesh, 0)->version, 0, 4), mix(&Get<Buffer*>(mesh, 8)->version, 0, 4), mix(&Get<Texture*>(data, 0)->version, 0, 4);
		if (type == 8)
			mix(Get<const void*>(a_shape, 0x160), 0, 3 * 0x14);
		const void* const fade = Get<const void*>(property, 0x60);
		bool fadeAbove = false;
		for (const void* node = Get<const void*>(a_shape, 0x30); node; node = Get<const void*>(node, 0x30)) {
			const void* const table = Get<const void*>(node, 0);
			if ((table != &g_node && table != &g_switch && table != &g_fade && table != &g_room && table != &g_cellRoom && table != &g_bsp) || (g_stranger && node == g_root))
				return 0;
			const std::uint32_t above = flags(node);
			mix(&above, 0, 4), mix(&node, 0, 8), mix(node, 0, 8), mix(node, 0xF8, 0x104), mix(node, 0x128, 0x154);
			if (table == &g_room || table == &g_cellRoom)
				mix(Get<const void*>(Get<const void*>(node, 0x128), 0x18), 0x1C, 0x3C);
			fadeAbove |= node == fade;
		}
		return fadeAbove ? hash | 1 : 0;
	}
	struct Quiet
	{
		struct Seen
		{
			std::uint64_t hash = 0;
			double since = 0.0;
		};
		std::unordered_map<const void*, Seen> shapes;
		std::uint32_t restarts = 0;
		double keptSince = 1e9;
	};
	long long g_quietChecked = 0;
	std::uint64_t g_faultsSeen = 0;

	struct Game
	{
		World& world;
		Lights flow;
		std::vector<Light> lights;
		double now = 1.0, step = 0.02;
		int place = 0;
		std::uint64_t rooms = 0;
		const void* refused = nullptr;  // a light that is switched off
		bool unreadable = false;        // no light's view can be read
		bool mayKeep = true;            // NeedsMap says so
		const void* undrawn = nullptr;  // a light that is walked and whose maps are not drawn
		std::function<void()> beforeWalk, beforeDraws;
		std::vector<std::string> errors;
		std::vector<Image> images;
		std::vector<double> prepared, walked;  // ms, each light and frame: the comparison; that and the walk
		std::map<const void*, Quiet> quiet;
		std::vector<std::set<const void*>> live;                       // each light: drawn into its own map of the frame
		std::map<const void*, std::pair<std::uint32_t, std::uint32_t>> known;  // each light: its record, and the rounds that has passed

		explicit Game(World& a_world) :
			world(a_world)
		{
			flow.log = [this](bool a_error, const std::string& a_text) {
				if (a_error)
					errors.push_back(a_text);
			};
		}
		/// What Flow::Collect asks of the game (LightShadowCache.cpp: WalkCall).
		template <class Since>
		struct GameCall
		{
			Game& game;
			const Light& light;
			std::vector<const void*>& shapes;
			bool& recorded;
			const Since& since;

			bool ReadKey(Key& o_key, bool& o_preprocess) const
			{
				std::memset(&o_key, 0, sizeof(o_key));
				std::copy_n(light.eye, 3, o_key.eye);
				o_key.radius = light.radius, o_key.kind = light.kind, o_key.rooms = game.rooms;
				for (const void* seen : game.world.volumes)
					o_key.rooms += light.strict ? reinterpret_cast<std::uintptr_t>(seen) * 0x9E3779B97F4A7C15ull : 0;
				o_preprocess = g_preprocess;
				return !game.unreadable;
			}
			template <class What>
			float Check(const What& a_what) const
			{
				a_what();
				game.prepared.push_back(since());
				if (game.beforeWalk)
					game.beforeWalk();
				return 0.25f;
			}
			void Walk(bool a_recorded) const
			{
				recorded = a_recorded;
				WalkAll(game.world, light, a_recorded ? &game.flow : nullptr, shapes);
			}
		};
		/// 1412CA110: what has neither a mesh nor a skin gets none (1412CA16A).
		static void Mark(const std::vector<const void*>& a_shapes, std::uint32_t a_bit)
		{
			for (const void* shape : a_shapes) {
				if (!Get<const void*>(shape, 0x138) && !Get<const void*>(shape, 0x130))
					continue;
				auto* lit = Get<Memory*>(Get<const void*>(shape, 0x128), 0x70);
				Put(lit, 0x1C, Get<std::uint32_t>(lit, 0x1C) | a_bit);
			}
		}
		/// One light's map from nothing, and the shapes it lights.
		Image FromScratch(const Light& a_light, std::vector<const void*>& o_shapes)
		{
			Image image = SoftGpu::Blank();
			WalkAll<Lights>(world, a_light, nullptr, o_shapes);
			const Map map = MakeMap(a_light);
			for (std::uint32_t v = 0; v < map.count; ++v)
				for (const void* shape : o_shapes)
					if (Casts(shape))
						DrawShape(shape, map.views[v], a_light.radius, image);
			return image;
		}
		/// Invariant 3: a_expected: something was not drawn as recorded in this frame, and nothing else changed.
		void Honest(std::uint32_t a_before, bool a_expected)
		{
			const auto& total = flow.total;
			Check(!a_expected || total.unexplained > a_before, "invariant 3: an inconsistency is counted from the first one on");
			g_faultsSeen += a_expected;
			Check(static_cast<std::uint32_t>(std::count_if(errors.begin(), errors.end(), [](const std::string& e) { return e.starts_with("SELF-CHECK"); })) == total.unexplained,
				"invariant 3: every inconsistency is logged");
			Check((Lights::Verdict(total).find("no difference") != std::string::npos) == (!total.unexplained && total.rounds), "invariant 3: there is a difference or there is none");
			for (const auto& light : lights) {
				const auto& entry = *flow.Find(IdOf(light));
				auto& [record, rounds] = known[light.id];
				Check(entry.why == Reason::kCount || entry.walk != flow.Frame() || entry.Rounds() == 0, "invariant 3: a light drawn the game's way has passed no round");
				if (record != entry.cache.restarts)
					Check(entry.Rounds() == 0, "invariant 3: a new record has passed no round"), record = entry.cache.restarts;
				rounds = entry.Rounds();
			}
		}
		/// It hangs below an entry of the list that hangs below another one.
		bool Nested(const void* a_shape) const
		{
			int listed = 0;
			for (const void* node = a_shape; node && !world.written.empty(); node = Get<const void*>(node, 0x30))
				listed += std::find(world.written.begin(), world.written.end(), node) != world.written.end();
			return listed > 1;
		}
		/// Invariant 1, for a light and what it reaches, after a frame.
		void Hold(const Light& a_light, const std::vector<const void*>& a_shapes, const std::set<const void*>& a_live)
		{
			auto& q = quiet[a_light.id];
			const auto& entry = *flow.Find(IdOf(a_light));
			std::unordered_map<const void*, Quiet::Seen> next;
			for (const void* shape : a_shapes)
				if (const auto hash = Nested(shape) ? 0 : StillHash(world, shape)) {
					const auto before = q.shapes.find(shape);
					next[shape] = before != q.shapes.end() && before->second.hash == hash ? before->second : Quiet::Seen{ hash, now };
				}
			q.shapes.swap(next);
			if (!flow.UsesKeptMap(entry) || q.restarts != entry.cache.restarts || q.keptSince > now)
				q.keptSince = now, q.restarts = entry.cache.restarts;
			if (now - q.keptSince < 1.0)
				return;
			std::unordered_map<const void*, bool> still;
			for (const auto& shape : entry.cache.record.Shapes())
				if (shape.kind != Lights::Rec::Kind::kDead)
					still[shape.object] = shape.kind == Lights::Rec::Kind::kStill && shape.reached;
			for (const auto& [shape, seen] : q.shapes)
				if (now - seen.since >= 1.0) {
					++g_quietChecked;
					Check(still[shape], "invariant 1: a second without a change, and not in the kept map");
					Check(!a_live.contains(shape), "invariant 1: a second without a change, and drawn");
				}
		}
		void Frame(bool a_checked = false)
		{
			if (!a_checked)
				quiet.clear();
			live.assign(lights.size(), {});
			const std::uint32_t unexplained = flow.total.unexplained;
			bool left = false;
			flow.BeginFrame(now += step, &place + place, RewrittenResources::NextFrame());
			for (const auto& light : lights)
				flow.See(IdOf(light));
			for (auto* shape : world.shapes)
				Put(Get<Memory*>(Get<const void*>(shape, 0x128), 0x70), 0x1C, std::uint32_t{ 0 });
			images.assign(lights.size(), {});
			std::vector<std::vector<const void*>> handed(lights.size());
			for (std::size_t i = 0; i < lights.size(); ++i) {
				const auto& light = lights[i];
				auto& entry = *flow.Current(IdOf(light));
				RewrittenResources::Take();
				auto& shapes = handed[i];
				shapes.reserve(world.shapes.size());
				bool recorded = false;
				const auto start = std::chrono::steady_clock::now();
				const auto since = [start] { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(); };
				const GameCall engine{ *this, light, shapes, recorded, since };
				// As LightShadowCache::Collect: with what the engine wrote down for the light, whatever that is.
				flow.Collect(IdOf(light), &entry, { .standing = StandingOf(true, light.id != refused, 0, false, true, true), .list = world.written, .sceneRoot = world.root, .number = light.number, .mayKeep = mayKeep }, engine);
				walked.push_back(since());
				// A list may give a shape twice to the game's own walk; and so do a root below another root, one that another thread shows meanwhile and a walk that is not the one asked for.
				Check(!g_images || !recorded || entry.starts.nested || g_intruder || beforeWalk || std::set<const void*>(shapes.begin(), shapes.end()).size() == shapes.size(), "a shape is handed over once");
				Mark(shapes, 1u << light.number);
			}
			std::vector<std::vector<char>> casts(lights.size());
			for (std::size_t i = 0; i < lights.size(); ++i)
				for (const void* shape : handed[i])
					casts[i].push_back(Casts(shape));
			if (beforeDraws)
				beforeDraws();
			for (std::size_t i = 0; i < lights.size(); ++i) {
				const auto& light = lights[i];
				auto& entry = *flow.Current(IdOf(light));
				const std::uint32_t slice = static_cast<std::uint32_t>((i + flow.Frame() / 7) % 4);  // the engine gives them out anew
				flow.gpu.slices[slice] = SoftGpu::Blank();
				if (light.id == undrawn)
					continue;
				const Map map = MakeMap(light);
				const bool kept = flow.UsesKeptMap(entry);
				for (const auto& shape : entry.cache.record.Shapes())
					left |= kept && !beforeWalk && !beforeDraws && (shape.object == g_unseen || shape.object == g_undrawn) && shape.kind == Lights::Rec::Kind::kStill && shape.reached &&
					        shape.casts == Lights::Rec::Casts::kYes && shape.probeFrame == flow.Frame();
				for (std::uint32_t v = 0; v < map.count; ++v) {
					if (kept)
						flow.BeginMap(IdOf(light), entry, v, map.count, slice);
					for (std::size_t s = 0; s < handed[i].size(); ++s) {
						if (!casts[i][s])
							continue;
						if (kept && flow.Sorting() && !flow.gpu.noDraws) {
							flow.SortPass(handed[i][s]);
							flow.BindTarget();
						}
						if (kept && !flow.gpu.target)
							live[i].insert(handed[i][s]);
						const bool probe = flow.gpu.target && flow.gpu.target != entry.kept.get();
						if (!(probe && flow.gpu.noProbes) && g_images)
							DrawShape(handed[i][s], map.views[v], light.radius, flow.gpu.target ? const_cast<SoftGpu::Map*>(flow.gpu.target)->image : flow.gpu.slices[slice]);
					}
					if (kept)
						flow.EndMap(map.views[v], true);
				}
				images[i] = flow.gpu.slices[slice];
			}
			Honest(unexplained, left);
		}
		void CheckFrame(const std::string& a_what)
		{
			Frame(true);
			std::map<const void*, std::uint32_t> marks;
			for (auto* shape : world.shapes)
				marks[shape] = Get<std::uint32_t>(Get<const void*>(Get<const void*>(shape, 0x128), 0x70), 0x1C);
			std::map<const void*, std::uint32_t> wanted;
			for (std::size_t i = 0; i < lights.size(); ++i) {
				std::vector<const void*> shapes;
				Check(FromScratch(lights[i], shapes) == images[i] || lights[i].id == undrawn, a_what + ": the map of light " + std::to_string(i));
				for (const void* shape : shapes)
					wanted[shape] |= 1u << lights[i].number;
				Hold(lights[i], shapes, live[i]);
			}
			for (const auto& [shape, bits] : marks)
				Check(bits == wanted[shape], a_what + ": the marks");
		}
	};

	Light MakeLight(int a_index, int a_kind, bool a_strict = false) { return { reinterpret_cast<const void*>(static_cast<std::uintptr_t>(0x10000 + a_index * 0x100)), { a_index * 7.0f, 0.0f, -10.0f }, 130.0f, a_kind, static_cast<std::uint32_t>(a_index + 1), a_strict }; }

	void Setup()
	{
		auto& classes = EngineScene::classes;
		classes.nodeWalks = { kChildren, kSwitch, kFade, kRoom, kCellRoom, kBsp };
		classes.bspWalk = kBsp;
		classes.billboardWalk = kBillboardWalk;
		classes.shapeWalk = kShapeWalk;
		classes.segmentsWalk = kSegments;
		classes.meshLodWalk = kMeshLod;
		classes.lodPartsWalk = kLodParts;
		classes.lightingRtti = g_rttiLighting;
		classes.positions = [](const void* a_shape, std::vector<float>& o_positions) {
			const auto* const mesh = Get<const void*>(a_shape, 0x138);
			const auto* const vertices = Get<const void*>(mesh, 0x20);
			o_positions.clear();
			for (std::size_t i = 0; vertices && i < Get<std::uint16_t>(a_shape, 0x15A); ++i)
				for (const float c : Get<std::array<float, 3>>(vertices, i * 24))
					o_positions.push_back(c);
			return vertices && Get<std::uint64_t>(mesh, 0x10) >> 44 & 1;
		};
	}

	// ---- 1. every field ------------------------------------------------------------------------------------------------------------------------

	struct Change
	{
		const char* name;
		std::function<bool(World&, Memory*)> make;  // false: does not apply to this shape
	};
	std::vector<Change> Changes()
	{
		const auto property = [](Memory* s) { return Get<Memory*>(s, 0x128); };
		const auto material = [property](Memory* s) { return Get<Memory*>(property(s), 0x78); };
		const auto fade = [property](Memory* s) { return Get<Memory*>(property(s), 0x60); };
		const auto add = [](Memory* m, std::size_t o, float d) { Put(m, o, Get<float>(m, o) + d); };
		const auto flip = [](Memory* m, std::size_t o, std::uint32_t bits) { Put(m, o, Get<std::uint32_t>(m, o) ^ bits); };
		const auto tested = [](Memory* s) { return Get<const void*>(s, 0x120) && Get<std::uint16_t>(Get<const void*>(s, 0x120), 0x30) & 0x200; };
		const auto parent = [](Memory* s) { return Get<Memory*>(s, 0x30); };
		const auto isA = [](Memory* n, const Table& t) { return Get<const void*>(n, 0) == &t; };
		std::vector<Change> list = {
			{ "moved", [=](World& w, Memory* s) { add(s, 0xA0, 4.0f), add(s, 0xE4, 4.0f); w.Bounds(w.root); return true; } },
			{ "turned", [=](World&, Memory* s) { add(s, 0x80, 0.5f); return true; } },
			{ "scaled", [=](World&, Memory* s) { add(s, 0xAC, 0.5f); return true; } },
			{ "bound", [=](World& w, Memory* s) { add(s, 0xF0, 1.0f); w.Bounds(w.root); return true; } },
			{ "hidden", [=](World&, Memory* s) { flip(s, 0xF4, 1); return true; } },
			{ "always drawn", [=](World&, Memory* s) { flip(s, 0xF4, 1u << 11); return true; } },
			{ "mesh LOD flag", [=](World&, Memory* s) { flip(s, 0xF4, 1u << 27); return true; } },
			{ "mesh", [=](World& w, Memory* s) { Put(s, 0x138, w.Mesh(w.F(1.0f, 12.0f))); return true; } },
			{ "vertex buffer", [=](World& w, Memory* s) { Put(Get<Memory*>(s, 0x138), 0, w.heap.NewBuffer()); return true; } },
			{ "index buffer", [=](World& w, Memory* s) { Put(Get<Memory*>(s, 0x138), 8, w.heap.NewBuffer()); return true; } },
			{ "vertices rewritten", [=](World&, Memory* s) { auto* b = Get<Buffer*>(Get<Memory*>(s, 0x138), 0); ++b->version; RewrittenResources::Note(b); return true; } },
			{ "indices rewritten", [=](World&, Memory* s) { auto* b = Get<Buffer*>(Get<Memory*>(s, 0x138), 8); ++b->version; RewrittenResources::Note(b); return true; } },
			{ "vertex layout", [=](World&, Memory* s) { flip(s, 0x148, 0x100); return true; } },
			{ "triangles", [=](World&, Memory* s) { Put(s, 0x158, static_cast<std::uint16_t>(Get<std::uint16_t>(s, 0x158) + 1)); return true; } },
			{ "draw flags", [=](World&, Memory* s) { Put(s, 0x109, static_cast<std::uint8_t>(Get<std::uint8_t>(s, 0x109) ^ 8)); return true; } },
			{ "property flags", [=](World&, Memory* s) { flip(property(s), 0x38, 1u << 4); return true; } },
			{ "property flags high", [=](World&, Memory* s) { flip(property(s), 0x3C, 1u << 4); return true; } },
			{ "refraction", [=](World&, Memory* s) { flip(property(s), 0x38, 1u << 15); return true; } },
			{ "another property", [=](World&, Memory* s) { Put(property(s), 0x00, static_cast<const void*>(&g_effect)); return true; } },
			{ "effect", [=](World& w, Memory* s) { auto* e = w.heap.New(0x40); Put(e, 0x20, e); Put(property(s), 0x68, e); return true; } },
			{ "effect's texture", [=](World&, Memory* s) { auto* e = Get<Memory*>(property(s), 0x68); if (!e) return false; Put(e, 0x20, e); return true; } },
			{ "material alpha", [=](World&, Memory* s) { Put(material(s), 0x80, 0.5f); return true; } },
			{ "alpha property gone", [=](World&, Memory* s) { if (!Get<void*>(s, 0x120)) return false; Put(s, 0x120, static_cast<void*>(nullptr)); return true; } },
			{ "alpha blending", [=](World&, Memory* s) { if (!Get<void*>(s, 0x120)) return false; flip(Get<Memory*>(s, 0x120), 0x30, 1); return true; } },
			{ "alpha test", [=](World&, Memory* s) { if (!Get<void*>(s, 0x120)) return false; flip(Get<Memory*>(s, 0x120), 0x30, 0x200); return true; } },
			{ "alpha threshold", [=](World&, Memory* s) { if (!tested(s)) return false; flip(Get<Memory*>(s, 0x120), 0x30, 0x40u << 16); return true; } },
			{ "texture", [=](World& w, Memory* s) { if (!tested(s)) return false; auto* t = w.heap.New(0x60); auto* d = w.heap.New(0x28); Put(d, 0, w.heap.NewTexture()); Put(t, 0x48, d); Put(material(s), 0x48, t); return true; } },
			{ "texture streamed in", [=](World& w, Memory* s) { if (!tested(s)) return false; Put(Get<Memory*>(Get<Memory*>(material(s), 0x48), 0x48), 0, w.heap.NewTexture()); return true; } },
			{ "texture rewritten", [=](World&, Memory* s) { if (!tested(s)) return false; auto* t = Get<Texture*>(Get<Memory*>(Get<Memory*>(material(s), 0x48), 0x48), 0); ++t->version; RewrittenResources::Note(t); return true; } },
			{ "texture clamp", [=](World&, Memory* s) { if (!tested(s)) return false; Put(material(s), 0x70, 0); return true; } },
			{ "fade node fades", [=](World&, Memory* s) { Put(fade(s), 0x130, 0.5f); return true; } },
			{ "fade node gone", [=](World&, Memory* s) { Put(fade(s), 0x130, 0.0f); return true; } },
			{ "fade amount", [=](World&, Memory* s) { Put(fade(s), 0x100, 0.0f); return true; } },
			{ "level of detail", [=](World&, Memory* s) { Put(fade(s), 0x152, static_cast<std::uint8_t>(Get<std::uint8_t>(fade(s), 0x152) ^ 3)); return true; } },
			{ "nothing of its level of detail", [=](World&, Memory* s) { if (const int t = Get<std::uint8_t>(s, 0x150); t != 5 && t != 6) return false; Put(fade(s), 0x152, static_cast<std::uint8_t>(0)); Put(fade(s), 0x153, static_cast<std::uint8_t>(0x20)); return true; } },
			{ "fade node hidden", [=](World&, Memory* s) { flip(fade(s), 0xF4, 1); return true; } },
			{ "node always drawn", [=](World&, Memory* s) { flip(fade(s), 0xF4, 1u << 11); return true; } },
			{ "detached", [=](World& w, Memory* s) { w.Detach(fade(s)); w.Bounds(w.root); return true; } },
			{ "shape detached", [=](World& w, Memory* s) { w.Detach(s); w.Bounds(w.root); return true; } },
			{ "attached elsewhere", [=](World& w, Memory* s) { auto* f = fade(s); w.Detach(f); w.Attach(w.homes[1], f); w.Bounds(w.root); return true; } },
			{ "freed", [=](World& w, Memory* s) { auto* f = fade(s); if (!parent(f)) return false; w.Detach(f); w.Free(f); w.Bounds(w.root); return true; } },
			{ "freed, and another one there", [=](World& w, Memory* s) { auto* f = fade(s); auto* home = parent(f); if (!home) return false; w.Detach(f); w.Free(f); w.Attach(home, w.Thing()); w.Bounds(w.root); return true; } },
			{ "a skin", [=](World&, Memory* s) { Put(s, 0x130, Get<const void*>(s, 0x130) ? nullptr : static_cast<const void*>(s)); return true; } },
			{ "something new", [=](World& w, Memory*) { w.Attach(w.homes[2], w.Thing()); w.Bounds(w.root); return true; } },
			{ "switched off", [=](World&, Memory* s) { if (!isA(parent(s), g_switch)) return false; Put(parent(s), 0x12C, -1); return true; } },
			{ "switched to another", [=](World& w, Memory* s) { if (!isA(parent(s), g_switch)) return false; w.Attach(parent(s), w.Shape(3, 0, 0, 40, fade(s))); w.Bounds(w.root); Put(parent(s), 0x12C, 1); return true; } },
			{ "switch's child out of date", [=](World&, Memory* s) { if (!isA(parent(s), g_switch)) return false; Put(parent(s), 0x134, Get<int>(parent(s), 0x134) + 1); return true; } },
			{ "room's mode", [=](World&, Memory* s) { if (!isA(parent(s), g_room)) return false; Put(parent(s), 0x130, Get<int>(parent(s), 0x130) == 1 ? 2 : 1); return true; } },
			{ "room's box", [=](World&, Memory* s) { if (!isA(parent(s), g_room)) return false; Put(parent(s), 0x130, 0); add(Get<Memory*>(Get<Memory*>(parent(s), 0x128), 0x18), 0x1C, -5.0f); return true; } },
			{ "room's box, the mode having been set", [=](World&, Memory* s) { auto* room = parent(s); if (!isA(room, g_room) || Get<int>(room, 0x130) != 0) return false; add(Get<Memory*>(Get<Memory*>(room, 0x128), 0x18), 0x1C, -5.0f); return true; } },
			{ "pre-processed answer", [=](World&, Memory* s) { if (!(Get<std::uint32_t>(s, 0xF4) & 1u << 12)) return false; flip(s, 0xF4, 1u << 20); return true; } },
			{ "pre-processed away", [=](World&, Memory* s) { flip(s, 0xF4, 1u << 12); return true; } },
			{ "pre-processed, seen", [=](World&, Memory* s) { flip(s, 0xF4, 1u << 12 | 1u << 20); return true; } },
			{ "node pre-processed away", [=](World&, Memory* s) { flip(fade(s), 0xF4, 1u << 12); return true; } },
			{ "parts of a mesh LOD", [=](World&, Memory* s) { if (Get<std::uint8_t>(s, 0x150) != 5) return false; flip(s, 0x160, 3); return true; } },
			{ "parts of a LOD shape", [=](World&, Memory* s) { if (Get<std::uint8_t>(s, 0x150) != 6) return false; flip(s, 0x1D8, 3); return true; } },
			{ "a segment's triangles", [=](World&, Memory* s) { if (Get<std::uint8_t>(s, 0x150) != 8) return false; flip(Get<Memory*>(s, 0x160), 0x14 + 0x0C, 3); return true; } },
			{ "a segment off", [=](World&, Memory* s) { if (Get<std::uint8_t>(s, 0x150) != 8) return false; Put(Get<Memory*>(s, 0x160), 0x14 + 0x10, std::uint8_t{ 0 }); return true; } },
			{ "all segments off", [=](World&, Memory* s) { if (Get<std::uint8_t>(s, 0x150) != 8) return false; Put(s, 0x16C, 0); return true; } },
			{ "a node where the shape was", [=](World& w, Memory* s) { std::memset(s + 0x100, 0, 0x100); Put(s, 0x00, static_cast<const void*>(&g_node)); w.lists[s].clear(); w.shapes.erase(std::find(w.shapes.begin(), w.shapes.end(), s)); w.Attach(s, w.Shape(3, 5, 5, 40, w.heap.New(0x188))); return true; } },
		};
		for (int i = 0; i < 8; ++i)
			list.push_back({ "texture placement", [=](World&, Memory* s) { if (!tested(s)) return false; add(material(s), 0x0C + i * 4u, 0.25f); return true; } });
		return list;
	}

	void EveryField()
	{
		int made = 0;
		for (const auto& change : Changes())
			for (const int type : { 3, 5, 6, 7, 8 })
				for (int kind = 0; kind <= 2; kind += 2)
					for (unsigned seed = 0; seed < 7; ++seed) {
						World world(seed * 31 + type);
						world.Build(25, type);
						g_preprocess = kind == 0 && seed % 2 == 0;
						std::optional<Cell> cell;
						if (seed >= 5)
							cell.emplace(world, 4, 1);
						Game game(world);
						game.lights = { MakeLight(0, kind, seed == 1 || seed == 3 || seed == 6) };
						for (int i = 0; i < 60; ++i)
							game.CheckFrame("1 before " + std::string(change.name));
						Check(game.flow.UsesKeptMap(*game.flow.Find(IdOf(game.lights[0]))), "1 the light has a kept map");
						Memory* shape = nullptr;
						for (int tries = 0; tries < 60; ++tries) {
							std::vector<const void*> seen;
							auto* any = world.AnyShape();
							game.FromScratch(game.lights[0], seen);
							if (std::find(seen.begin(), seen.end(), any) != seen.end() && change.make(world, any)) {
								shape = any;
								break;
							}
						}
						if (!shape)
							continue;
						if (cell)
							cell->Write();  // what is gone is on no list
						++made;
						const std::string what = std::string("1 ") + change.name + ", type " + std::to_string(type) + ", light " + std::to_string(kind);
						game.CheckFrame(what + ", the same frame");
						for (int i = 0; i < 50; ++i)
							game.CheckFrame(what + ", afterwards");
						Check(game.errors.empty(), what + ": the self-check has nothing to say");
						RewrittenResources::Forget();
					}
		Check(made > 1500, "1 most changes apply");
		std::printf("1 %d changes of a single field\n", made);
	}

	/// A write that comes after a light was compared, on another thread, counts in the next frame.
	void LateWrites()
	{
		int seen = 0;
		for (unsigned seed = 0; seed < 30; ++seed) {
			World world(seed + 300);
			world.Build(30);
			g_preprocess = false;
			Game game(world);
			game.lights = { MakeLight(0, 0), MakeLight(1, 2) };
			for (int i = 0; i < 80; ++i)
				game.CheckFrame("1 before a late write");
			std::vector<const void*> still;
			for (const auto& shape : game.flow.Find(IdOf(game.lights[0]))->cache.record.Shapes())
				if (shape.kind == Lights::Rec::Kind::kStill && shape.reached && shape.casts == Lights::Rec::Casts::kYes)
					still.push_back(shape.object);
			auto* buffer = Get<Buffer*>(Get<void*>(still[static_cast<std::size_t>(world.I(static_cast<int>(still.size())))], 0x138), 0);
			auto* const late = buffer;
			const auto write = [&] {
				if (std::exchange(buffer, nullptr))
					++late->version, RewrittenResources::Note(late);
			};
			(seed % 2 ? game.beforeDraws : game.beforeWalk) = write;  // after all lights were compared, or after the first
			const auto again = [&game] { return game.flow.total.parts + game.flow.total.wholeMaps; };  // whole: a buffer at an address that was written over in another world is of unknown size
			const auto before = again();
			game.Frame();
			game.beforeDraws = game.beforeWalk = nullptr;
			for (int i = 0; i < 60; ++i)
				game.CheckFrame("1 the frame after a late write, and on");
			seen += again() != before;
			RewrittenResources::Forget();
		}
		Check(seen > 15, "1 late writes that show: " + std::to_string(seen));
	}

	// ---- 2. random sequences ------------------------------------------------------------------------------------------------------------------

	void Sequences()
	{
		const auto changes = Changes();
		int kept = 0, frames = 0, races = 0;
		std::uint32_t rounds = 0, parts = 0, whole = 0, inPart = 0;
		g_grows = false;  // a mesh may be written over before any light has seen it: nobody knows then
		for (unsigned seed = 0; seed < 24; ++seed) {
			World world(seed + 900);
			world.Build(60);
			g_preprocess = false;
			std::optional<Cell> cell;
			if (seed >= 14)
				cell.emplace(world, 6);
			Game game(world);
			game.lights = { MakeLight(0, 0), MakeLight(1, 2, seed % 4 == 3), MakeLight(2, 0, seed % 3 == 0) };
			game.now = 100.0;
			static constexpr double steps[] = { 0.02, 0.004, 0.0167, 0.033, 0.06 };  // seconds in a frame
			game.step = steps[seed % 5];
			for (int n = seed % 4 == 1 ? 0 : 2 + world.I(6); n > 0; --n)
				world.AddHabit(world.I(World::kHabits));
			const int races100 = seed % 2 ? 20 : 0;
			for (int i = 0; i < 1400; ++i) {
				g_turned = world.I(2) == 0;
				if (!world.habits.empty())
					world.Habits(i);
				if (world.I(seed % 3 ? 40 : 6) == 0)
					for (int tries = 0; tries < 5; ++tries)
						if (const auto& change = changes[static_cast<std::size_t>(world.I(static_cast<int>(changes.size()) - 9))]; std::string_view(change.name) != "another property" && change.make(world, world.AnyShape()))
							break;
				if (world.I(500) == 0)
					game.lights[1].eye[0] += 3.0f;
				if (cell) {
					if (const int what = world.I(Cell::kChanges); world.I(30) == 0 && (what != 3 || cell->none || world.I(6) == 0)) {
						cell->Change(what);
						world.Bounds(world.root);
					}
					cell->Write();
				}
				if (world.I(100) < races100) {
					++races;
					const auto race = [&] {
						auto* s = world.AnyShape();
						auto* f = Get<Memory*>(Get<const void*>(s, 0x128), 0x60);
						switch (world.I(cell ? 5 : 4)) {
						case 4: if (!world.written.empty()) Cell::Flip(world.written[world.I(2) ? 0u : static_cast<std::size_t>(world.I(static_cast<int>(world.written.size())))]); break;
						case 0: Put(f, 0x130, Get<float>(f, 0x130) < 1.0f ? 1.0f : 0.4f); break;
						case 3: { auto* hides = world.I(2) ? s : f; Put(hides, 0xF4, Get<std::uint32_t>(hides, 0xF4) ^ 1u); } break;
						case 1: Put(f, 0x152, static_cast<std::uint8_t>(1 + world.I(3))); break;
						default: Put(f, 0x100, Get<float>(f, 0x100) == 0.0f ? 1.0f : 0.0f); break;
						}
					};
					(world.I(2) ? game.beforeWalk : game.beforeDraws) = race;
					game.Frame();
					game.beforeWalk = game.beforeDraws = nullptr;
				} else {
					game.CheckFrame("2 a frame");
				}
			}
			Check(game.errors.empty(), "2 the self-check has nothing to say" + (game.errors.empty() ? std::string() : ": " + game.errors[0] + (game.errors.size() > 1 ? game.errors[1] : "")));
			frames += 1400 * 3;
			kept += static_cast<int>(game.flow.total.keptFrames);
			rounds += game.flow.total.rounds;
			parts += game.flow.total.parts, whole += game.flow.total.wholeMaps;
			inPart += game.flow.total.parts > game.flow.total.wholeMaps * 2;
			RewrittenResources::Forget();
		}
		g_turned = false;
		g_grows = true;
		Check(kept > frames * 3 / 4 && rounds > 10, "2 the lights had their kept maps");
		Check(g_quietChecked > 1000000, "2 invariant 1 had something to say");
		std::printf("2 invariant 1 held for %lld shapes in all frames so far\n", g_quietChecked);
		std::printf("2 %d light-frames, %d with a kept map, %u parts and %u whole maps drawn, %d frames with a change by another thread, %u self-check rounds passed\n", frames, kept, parts, whole, races, rounds);
		// Not in all: where a mesh lies at the address of one that was written over in another world, its place is not known (RewrittenResources::Ever).
		Check(inPart >= 20, "2 most changes are drawn again in part: " + std::to_string(inPart));
	}

	/// One placed thing arrives: ten shapes that stand still, and one part that never does.
	void MixedThing()
	{
		for (int mode = 0; mode < 6; ++mode) {
			World world(5);
			world.Build(20);
			g_preprocess = false;
			Game game(world);
			game.lights = { MakeLight(0, 2) };
			for (int i = 0; i < 100; ++i)
				game.CheckFrame("2 before the thing");
			const auto before = game.flow.Look();
			auto* thing = world.Node(g_fade);
			for (int i = 0; i < 10; ++i)
				world.Attach(thing, world.Shape(3, static_cast<float>(i * 4 - 20), 10.0f, 30.0f, thing));
			auto* spinner = world.Shape(3, 0, -10, 30, thing);
			auto* holder = world.Node(mode == 3 ? g_strange : mode >= 4 ? g_switch : g_node);
			world.Attach(holder, spinner);
			if (mode == 5)
				world.Attach(holder, world.Shape(3, 8, -10, 30, thing));
			world.Attach(thing, holder);
			world.Attach(world.homes[1], thing);
			world.Bounds(world.root);
			for (int i = 0; i < 400; ++i) {
				if (mode == 0)
					Put(spinner, 0x80, static_cast<float>(i % 97) * 0.01f);
				if (mode == 2)
					Put(holder, 0xF0, Get<float>(spinner, 0xF0) + static_cast<float>(i % 3) * 0.01f);
				if (mode == 4)
					Put(holder, 0x12C, i % 2 - 1);
				if (mode == 5 && i % 60 == 59) {  // the children of a switch node trade places
					std::swap(world.lists[holder][0], world.lists[holder][1]);
					world.Relist(holder);
				}
				game.CheckFrame("2 a thing with a part that never stops, " + std::to_string(mode));
			}
			const auto after = game.flow.Look();
			Check(after.still >= before.still + 10 && after.moving <= before.moving + 1, "2 its other shapes are still: " + std::to_string(mode));
			RewrittenResources::Forget();
		}
	}

	/// The self-check with something wrong now and then, among things that never stop.
	void Faults()
	{
		std::uint32_t found = 0, faults = 0;
		for (unsigned seed = 0; seed < 16; ++seed) {
			World world(seed + 4000);
			world.Build(60);
			g_preprocess = false;
			Game game(world);
			game.lights = { MakeLight(0, 0), MakeLight(1, 2) };
			game.now = 100.0;
			for (int n = seed % 2 ? 0 : 1 + world.I(3); n > 0; --n)
				world.AddHabit(world.I(2));
			std::vector<const void*> seen;
			for (int i = 0; i < 9000; ++i) {
				world.Habits(i);
				if (i % 3000 == 400) {
					seen.clear();
					for (const auto& shape : game.flow.Find(IdOf(game.lights[0]))->cache.record.Shapes())
						if (shape.kind == Lights::Rec::Kind::kStill && shape.reached && shape.casts == Lights::Rec::Casts::kYes)
							seen.push_back(shape.object);
					if (!seen.empty())
						(i / 3000 % 2 ? g_undrawn : g_unseen) = seen[static_cast<std::size_t>(world.I(static_cast<int>(seen.size())))], ++faults;
				}
				if (i % 3000 == 2900) {
					g_unseen = g_undrawn = nullptr;
					++game.place;
				}
				if (seed % 5 == 4 && i % 1000 == 999)
					game.lights[0].eye[1] += 0.5f;
				game.Frame();
			}
			g_unseen = g_undrawn = nullptr;
			found += game.flow.total.unexplained;
			RewrittenResources::Forget();
		}
		Check(g_faultsSeen > 20 && found >= g_faultsSeen / 2, "4 faults were found");
		std::printf("4 %u faults, %u inconsistencies counted\n", faults, found);
	}

	// ---- 3. what is never still -------------------------------------------------------------------------------------------------------------------

	/// The space a shape is taken to fill holds all its vertices; what is not known is everywhere.
	void Spaces(World& a_world)
	{
		EngineScene scene;
		for (int i = 0; i < 500; ++i) {
			auto* const fade = a_world.Node(g_fade);
			auto* const shape = a_world.Shape(3, a_world.F(-90, 90), a_world.F(-90, 90), 30, fade);
			a_world.Attach(fade, shape);
			const float a = a_world.F(-3, 3), b = a_world.F(-3, 3), odd = i % 5 ? 1.0f : a_world.F(0.5f, 2.0f);
			const float ca = std::cos(a), sa = std::sin(a), cb = std::cos(b), sb = std::sin(b);
			const float turn[9] = { ca * odd, -sa * cb, sa * sb, sa * odd, ca * cb, -ca * sb, 0, sb, cb };
			Put(shape, 0x7C, turn);
			Put(shape, 0xAC, a_world.F(0.1f, 5.0f));
			EngineScene::ShapeState state;
			scene.Read(shape, state);
			Check(EngineScene::Space(state).r > 1e29f && !EngineScene::Measured(state), "3 not measured: everywhere");
			EngineScene::NewFrame();
			EngineScene::Measure(shape, state);
			const Sphere space = EngineScene::Space(state), now = EngineScene::SpaceNow(shape);
			Check(EngineScene::Measured(state) && std::memcmp(&space, &now, sizeof(space)) == 0 && space.r < 1000.0f, "3 measured");
			const void* const vertices = Get<const void*>(Get<const void*>(shape, 0x138), 0x20);
			const auto t = Get<std::array<float, 3>>(shape, 0xA0);
			for (std::size_t v = 0; v < kVertices; ++v) {
				const auto p = Get<std::array<float, 3>>(vertices, v * 24);
				float square = 0.0f;
				for (std::size_t k = 0; k < 3; ++k) {
					const float w = (turn[k * 3] * p[0] + turn[k * 3 + 1] * p[1] + turn[k * 3 + 2] * p[2]) * Get<float>(shape, 0xAC) + t[k];
					square += (w - (&space.x)[k]) * (w - (&space.x)[k]);
				}
				Check(std::sqrt(square) <= space.r, "3 every vertex is in the space");
			}
			const Sphere bound = Get<Sphere>(shape, 0xE4);
			const float d[3] = { bound.x - space.x, bound.y - space.y, bound.z - space.z };
			Check(std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]) + bound.r <= space.r * 1.0001f, "3 so is the engine's bound");
		}
		// What cannot be measured: no copy, a copy that cannot be read, another layout, numbers that are none.
		for (int how = 0; how < 4; ++how) {
			auto* const shape = a_world.Shape(3, 0, 0, 30, a_world.Node(g_fade));
			auto* const mesh = Get<Memory*>(shape, 0x138);
			if (how == 0)
				Put(mesh, 0x20, static_cast<void*>(nullptr));
			if (how == 2)
				Put(mesh, 0x10, std::uint64_t{ 6 });
			if (how == 3)
				Put(Get<Memory*>(mesh, 0x20), 24, std::numeric_limits<float>::quiet_NaN());
			const auto positions = EngineScene::classes.positions;
			if (how == 1)
				EngineScene::classes.positions = nullptr;
			EngineScene::ShapeState state;
			scene.Read(shape, state);
			EngineScene::NewFrame();
			EngineScene::Measure(shape, state);
			EngineScene::classes.positions = positions;
			Check(EngineScene::Space(state).r > 1e29f && !EngineScene::Measured(state), "3 what cannot be measured is everywhere");
		}
		auto* const shape = a_world.Shape(3, 0, 0, 30, a_world.Node(g_fade));
		EngineScene::ShapeState state;
		scene.Read(shape, state);
		Check(scene.Same(shape, state), "3 the same shape");
		Put(shape, 0x130, shape);
		Check(!scene.Same(shape, state) && scene.Difference(shape, state) == "skin", "3 a skin is a change, and named");
	}

	void NeverStill()
	{
		World world(3);
		world.Build(2);
		EngineScene scene;
		auto* fade = world.Node(g_fade);
		world.Attach(world.homes[1], fade);
		const auto fresh = [&](int a_type = 3) {
			auto* shape = world.Shape(a_type, 0, 0, 30, fade);
			world.Attach(fade, shape);
			return shape;
		};
		const auto expect = [&](const void* a_object, std::uint8_t a_why, const char* a_what) { Check(scene.Unkept(a_object) == a_why, std::string("3 ") + a_what); };
		using E = EngineScene;
		for (const int type : { 3, 5, 6, 7, 8 })
			expect(fresh(type), E::kStill, "a shape that may be still");
		const std::pair<int, std::uint8_t> types[] = { { 1, E::kParticles }, { 2, E::kParticles }, { 4, E::kDynamicMesh }, { 11, E::kDynamicMesh }, { 9, E::kLandLod }, { 10, E::kInstances }, { 12, E::kLines }, { 13, E::kLines },
			{ 0, E::kOtherType }, { 14, E::kOtherType } };
		for (const auto& [type, why] : types)
			expect(fresh(type), why, "a type");
		auto* s = fresh();
		Put(s, 0x00, static_cast<const void*>(&g_strangeShape));
		expect(s, E::kOwnWalk, "a shape with a walk of its own");
		s = fresh();
		Put(s, 0x130, s);
		expect(s, E::kSkinned, "a skin");
		s = fresh();
		Put(s, 0x138, static_cast<void*>(nullptr));
		expect(s, E::kNoMesh, "no mesh");
		s = fresh();
		Get<Buffer*>(Get<void*>(s, 0x138), 0)->desc.Usage = D3D11_USAGE_DYNAMIC;
		expect(s, E::kRewritable, "a dynamic buffer");
		s = fresh();
		Get<Buffer*>(Get<void*>(s, 0x138), 8)->desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
		expect(s, E::kRewritable, "a buffer the GPU writes");
		for (const auto& [bit, why] : { std::pair{ 1, E::kSkinned }, { 33, E::kShaderMoves }, { 45, E::kShaderMoves }, { 61, E::kShaderMoves } }) {
			s = fresh();
			Put(Get<void*>(s, 0x128), 0x38, 1ull << bit);
			expect(s, why, "a flag");
		}
		s = fresh();
		auto* alpha = world.heap.New(0x38);
		Put(alpha, 0x30, std::uint32_t{ 0x200 });
		Put(s, 0x120, alpha);
		Get<Texture*>(Get<void*>(Get<void*>(Get<void*>(Get<void*>(s, 0x128), 0x78), 0x48), 0x48), 0)->desc.BindFlags = D3D11_BIND_RENDER_TARGET;
		expect(s, E::kDrawnTexture, "a texture that is drawn on");
		s = fresh();
		Put(s, 0x128, static_cast<void*>(nullptr));
		expect(s, E::kStill, "no property: never handed over");
		auto* const nowhere = reinterpret_cast<void*>(std::uintptr_t{ 0xDEAD0000 });
		s = fresh();
		Put(Get<void*>(s, 0x128), 0x60, nowhere);
		expect(s, E::kForeignFade, "a fade node that is not above it");
		// One that was right when it was recorded and is not there any more: not looked into, neither when compared nor below a hidden node.
		s = fresh();
		EngineScene::ShapeState state;
		scene.Read(s, state);
		Check(scene.Same(s, state), "3 the same");
		Put(Get<void*>(s, 0x128), 0x60, nowhere);
		Check(!scene.Same(s, state), "3 not the same");
		Put(fade, 0xF4, Get<std::uint32_t>(fade, 0xF4) | 1);

		expect(world.Node(g_billboard), E::kBillboard, "a billboard");
		expect(world.Node(g_decal), E::kOwnWalk, "decals");
		expect(world.Node(g_strange), E::kOwnWalk, "an unknown class");
		auto* actor = world.Node(g_fade);
		auto* reference = world.heap.New(0x100);
		Put(reference, 0x14, std::uint32_t{ 0x14 });
		Put(reference, 0x1A, std::uint8_t{ 62 });
		Put(actor, 0xF8, reference);
		expect(actor, E::kCharacter, "a character");
		Put(reference, 0x1A, std::uint8_t{ 61 });
		expect(actor, E::kStill, "a placed object");

		// What is walked for good is compared by what the answer about it depends on.
		EngineScene::NodeState nodeClass;
		scene.ReadClass(actor, nodeClass);
		Check(scene.SameClass(actor, nodeClass), "3 a node is of its class");
		Put(actor, 0xF8, world.heap.New(0x100));
		Check(!scene.SameClass(actor, nodeClass), "3 not when it is the 3D of something else");
		scene.ReadClass(actor, nodeClass);
		Put(actor, 0x00, static_cast<const void*>(&g_strange));
		Check(!scene.SameClass(actor, nodeClass), "3 nor when it is another object");
		Put(actor, 0x00, static_cast<const void*>(&g_fade));
		Put(actor, 0xF8, reference);
		EngineScene::ShapeState shapeClass;
		scene.ReadClass(fresh(1), shapeClass);
		Check(scene.SameClass(fresh(1), shapeClass) && !scene.SameClass(actor, shapeClass), "3 a shape's class");

		auto* named = fresh();
		world.Attach(actor, named);
		Check(EngineScene::Describe(named) == "'shape' < 'node', reference 00000014", "3 the report names a shape: " + EngineScene::Describe(named));
		const auto raw = EngineScene::ReadRaw(named);
		Check(EngineScene::DescribeRaw(raw, raw).find("no field changed") != std::string::npos, "3 the report: nothing changed");
		Put(Get<void*>(named, 0x128), 0x38, 0x12345678ull);
		Put(Get<void*>(Get<void*>(named, 0x128), 0x78), 0x80, 0.5f);
		const auto text = EngineScene::DescribeRaw(raw, EngineScene::ReadRaw(named));
		Check(text.find(" property+038: ") != std::string::npos && text.find(" -> 12345678") != std::string::npos && text.find(" material+080: 3F800000 -> 3F000000") != std::string::npos, "3 the report: " + text);
		Check(EngineScene::DescribeRaw(raw, EngineScene::ReadRaw(s)).find("not there") != std::string::npos, "3 the report: another object");
		Spaces(world);
	}

	// ---- 4. the self-check --------------------------------------------------------------------------------------------------------------------------

	struct Scene
	{
		World world;
		Game game;
		explicit Scene(unsigned a_seed, std::vector<Light> a_lights) :
			world((World(a_seed))), game(world)
		{
			world.Build(60);
			g_preprocess = false;
			game.lights = std::move(a_lights);
			game.now = 100.0;
		}
		~Scene() { RewrittenResources::Forget(); }
		void Run(int a_frames)
		{
			for (int i = 0; i < a_frames; ++i)
				game.Frame();
		}
		const Lights::Stats& Total() const { return game.flow.total; }
		Lights::Light& Of(int a_light) { return *game.flow.Find(IdOf(game.lights[static_cast<std::size_t>(a_light)])); }
		/// One with an image in the light's kept map.
		Memory* Still(int a_light)
		{
			const auto& shapes = Of(a_light).cache.record.Shapes();
			for (std::size_t tries = 0; tries < 10000; ++tries)
				if (const auto& any = shapes[static_cast<std::size_t>(world.I(static_cast<int>(shapes.size())))]; any.kind == Lights::Rec::Kind::kStill && any.casts == Lights::Rec::Casts::kYes) {
					Image image = SoftGpu::Blank();
					DrawShape(any.object, MakeMap(game.lights[static_cast<std::size_t>(a_light)]).views[0], 130.0f, image);
					if (image != SoftGpu::Blank())
						return const_cast<Memory*>(static_cast<const Memory*>(any.object));
				}
			return nullptr;
		}
		Memory* Casting(int a_light)
		{
			for (;;) {
				std::vector<const void*> seen;
				auto* any = world.AnyShape();
				game.FromScratch(game.lights[static_cast<std::size_t>(a_light)], seen);
				Image image = SoftGpu::Blank();
				if (std::find(seen.begin(), seen.end(), any) != seen.end() && Casts(any))
					DrawShape(any, MakeMap(game.lights[static_cast<std::size_t>(a_light)]).views[0], 130.0f, image);
				if (image != SoftGpu::Blank())
					return any;
			}
		}
	};

	/// A light in a corner, and a shape light 0 casts a shadow of and that one does not reach.
	Light Corner()
	{
		Light light = MakeLight(1, 2);
		light.eye[0] = 50.0f, light.eye[1] = 50.0f, light.eye[2] = 60.0f, light.radius = 30.0f;
		return light;
	}
	Memory* OutsideOf(Scene& a_scene, const Light& a_light)
	{
		for (;;) {
			std::vector<const void*> seen;
			auto* shape = a_scene.Still(0);
			a_scene.game.FromScratch(a_light, seen);
			if (std::find(seen.begin(), seen.end(), shape) == seen.end())
				return shape;
		}
	}

	/// Written over while it is hidden; it moves after it has been shown again and has settled: nothing of the larger image stays.
	void WrittenWhileHidden()
	{
		for (unsigned seed = 0; seed < 20; ++seed) {
			Scene s(seed + 350, { MakeLight(0, 0) });
			s.Run(100);
			auto* const shape = s.Still(0);
			auto* const buffer = Get<Buffer*>(Get<void*>(shape, 0x138), 0);
			const auto flip = [shape] { Put(shape, 0xF4, Get<std::uint32_t>(shape, 0xF4) ^ 1u); };
			flip();
			s.Run(5);
			buffer->version = 3;
			RewrittenResources::Note(buffer);
			s.Run(5);
			flip();
			for (int i = 0; i < 150; ++i) {
				if (i % 50 == 40) {
					Put(shape, 0xA0, Get<float>(shape, 0xA0) + 9.0f);
					Put(shape, 0xE4, Get<float>(shape, 0xE4) + 9.0f);
					s.world.Bounds(s.world.root);
				}
				s.game.CheckFrame("1 written over while it was hidden");
			}
		}
	}

	void SelfCheck()
	{
		const std::vector<Light> three = { MakeLight(0, 0), MakeLight(1, 2), MakeLight(2, 0) };
		{
			Scene s(1, three);
			s.Run(9000);  // three minutes: a round every half minute
			Check(s.Total().rounds >= 5 && s.game.flow.Look().checked == 3 && s.game.errors.empty(), "4 every light is checked");
			Check(s.Total().voided[static_cast<std::size_t>(Void::kNothingDrawn)] == 0 && s.Total().probeDraws > 0, "4 with draws");
		}
		{
			Scene s(2, { MakeLight(0, 0), Corner() });
			s.Run(4000);
			const auto rounds = s.Of(1).Rounds();
			++Get<Buffer*>(Get<void*>(OutsideOf(s, Corner()), 0x138), 0)->version;  // nobody says so
			s.Run(9000);
			Check(s.Total().unexplained == 1 && s.Total().failures == 1 && !s.game.errors.empty() && s.game.errors[0].find("texels of its kept map differ") != std::string::npos, "4 an unreported rewrite is found");
			Check(s.game.errors.size() > 1 && s.game.errors[1].find("reference") != std::string::npos, "4 and the objects named");
			Check(s.Of(0).why == Reason::kFailedCheck && !s.game.flow.UsesKeptMap(s.Of(0)), "4 the light is drawn the game's way");
			Check(s.Of(1).Rounds() > rounds + 3, "4 the other one goes on");
			s.game.CheckFrame("4 after a failed check");
			s.game.place = 1;
			s.Run(100);
			Check(s.game.flow.UsesKeptMap(s.Of(0)), "4 another chance in another place");
		}
		{
			Scene s(3, { MakeLight(0, 0) });
			s.game.flow.gpu.copyOffset = 1;
			s.Run(400);
			Check(s.Total().unexplained == 1 && s.Total().failures == 1 && s.Total().rounds == 0 && s.game.errors[0].find("kept map it was copied from") != std::string::npos, "4 a copy into the wrong slice is found");
		}
		{
			Scene s(4, { MakeLight(0, 0) });
			s.game.flow.gpu.noJoin = true;
			for (int i = 0; i < 400; ++i) {
				if (i % 20 == 0) {
					auto* shape = s.Casting(0);
					Put(shape, 0x80, Get<float>(shape, 0x80) + 0.1f);
				}
				s.game.Frame();
			}
			Check(s.Total().unexplained == 1 && s.Total().failures == 1 && s.game.errors[0].find("lack what its kept map holds") != std::string::npos, "4 a join that does not happen is found");
		}
		{
			Scene s(5, { MakeLight(0, 0) });
			s.game.flow.gpu.noDraws = true;  // the hooks on the draws are not there
			s.Run(400);
			Check(s.Total().rounds == 0 && s.Of(0).why == Reason::kNothingCasts, "4 draws that pass by are no passed check");
			s.game.CheckFrame("4 and the map is right");
		}
		{
			Scene s(6, { MakeLight(0, 0) });
			// Everything that casts is there, the kept map is empty by mistake, and so is the second drawing.
			s.game.flow.gpu.noProbes = true;
			s.Run(1);
			while (!s.game.flow.UsesKeptMap(s.Of(0)))
				s.Run(1);
			s.Of(0).kept->image = SoftGpu::Blank();
			s.Run(400);
			Check(s.Total().rounds == 0 && s.Total().voided[static_cast<std::size_t>(Void::kNothingDrawn)] >= 1, "4 two empty maps are no passed check");
		}
		{
			Scene s(7, three);
			s.Run(100);
			for (int i = 0; i < 9000; ++i) {  // something in light 0's map alone changes all the time
				if (i % 10 == 0) {
					s.Of(0).cache.Restart(s.game.flow.Time(), s.game.flow.Frame(), Reason::kViewChanges);
					s.game.lights[0].eye[0] += 0.001f;
				}
				s.game.Frame();
			}
			Check(s.Of(1).Rounds() >= 2 && s.Of(2).Rounds() >= 2 && s.Of(0).Rounds() <= 1, "4 a light that never rests does not hold up the others");
		}
		{
			Scene s(8, { MakeLight(0, 0), Corner() });
			s.Run(100);
			int spun = 0;
			for (int i = 0; i < 6000; ++i) {  // light 0 keeps its map, and a part of it changes in every frame: never a quiet one
				// Another one each time: one that keeps changing is not in the kept map.
				const auto& shapes = s.Of(0).cache.record.Shapes();
				std::vector<const void*> seen;  // what the other light has in its record, whether it reaches it or not
				for (const auto& known : s.Of(1).cache.record.Shapes())
					seen.push_back(known.object);
				for (std::size_t n = 0; n < shapes.size(); ++n)
					if (const auto& any = shapes[(n + static_cast<std::size_t>(i) * 7) % shapes.size()]; any.kind == Lights::Rec::Kind::kStill && any.reached && any.casts == Lights::Rec::Casts::kYes &&
																												 std::find(seen.begin(), seen.end(), any.object) == seen.end()) {
						Put(const_cast<void*>(any.object), 0xAC, 1.0f + static_cast<float>(++spun % 97) * 0.001f);
						break;
					}
				s.game.Frame();
			}
			Check(s.game.errors.empty(), "4 changes are no failure");
			Check(Voided(s.Total()) >= 3 && s.Of(0).Rounds() <= 1 && s.Of(1).Rounds() >= 3 && s.game.flow.UsesKeptMap(s.Of(0)),
				"4 rounds are given up, and the other light gets its own: " + std::to_string(Voided(s.Total())) + ", " + std::to_string(s.Of(0).Rounds()) + ", " + std::to_string(s.Of(1).Rounds()));
		}
		{
			int wrong = 0;
			std::uint32_t given = 0, passed = 0;
			for (unsigned seed = 0; seed < 20; ++seed) {
				Scene s(seed + 40, { MakeLight(0, 0) });
				while (!s.Total().keptFrames)
					s.Run(1);
				for (int i = 0; i < 900; ++i) {  // whatever is drawn again fades at that moment, and only then
					if (i < 400) {
						const auto change = [&](bool a_there) {
							for (auto* node : s.world.nodes)
								if (Get<const void*>(node, 0) != &g_fade)
									continue;
								else if (seed % 3 == 2)
									Put(node, 0xF4, Get<std::uint32_t>(node, 0xF4) ^ 1u);  // hidden
								else
									Put(node, seed % 3 ? 0x130 : 0x100, !a_there ? 1.0f : seed % 3 ? 0.3f : 0.0f);
						};
						s.game.beforeWalk = [&] { change(true); };
						s.game.Frame();
						s.game.beforeWalk = nullptr;
						change(false);
					}
					s.game.CheckFrame("4 after a race");
				}
				wrong += static_cast<int>(s.game.errors.size());
				given += Voided(s.Total()), passed += s.Total().rounds;
			}
			Check(wrong == 0 && given > 0 && passed > 0, "4 a change by another thread is no failure: " + std::to_string(wrong) + ", " + std::to_string(given) + ", " + std::to_string(passed));
		}
		{
			// The same just when objects are drawn for the comparison: the round is void, with the reason, and nothing else is said.
			for (int how = 0; how < 4; ++how) {
				Scene s(static_cast<unsigned>(how) + 80, { MakeLight(0, 0) });
				s.Run(60);
				std::uint32_t met = 0;
				for (int i = 0; i < 2000; ++i) {
					bool there = false;
					const auto change = [&] {
						for (auto* node : s.world.nodes)
							if (Get<const void*>(node, 0) != &g_fade)
								continue;
							else if (how == 0)  // hidden
								Put(node, 0xF4, Get<std::uint32_t>(node, 0xF4) ^ 1u);
							else if (how < 3)
								Put(node, how == 1 ? 0x130 : 0x100, there ? 1.0f : how == 1 ? 0.3f : 0.0f);
						for (auto* shape : s.world.shapes)
							if (how == 3)
								Put(shape, 0xF4, Get<std::uint32_t>(shape, 0xF4) ^ 1u);
						there = !there;
					};
					s.game.beforeWalk = [&] {
						const auto& shapes = s.Of(0).cache.record.Shapes();
						if (std::any_of(shapes.begin(), shapes.end(), [&](const auto& a_shape) { return a_shape.kind == Lights::Rec::Kind::kStill && a_shape.probeFrame == s.game.flow.Frame(); }))
							change(), ++met;
					};
					s.game.Frame();
					s.game.beforeWalk = nullptr;
					if (there)
						change();
				}
				Check(met > 3 && s.game.errors.empty() && s.Total().voided[static_cast<std::size_t>(Void::kObjectChanged)] + s.Total().voided[static_cast<std::size_t>(Void::kMapChanged)] >= met,
					"4 a change while objects are drawn for the comparison, " + std::to_string(how) + ": " + std::to_string(met) + ", " + std::to_string(s.game.errors.size()));
				Check(!s.game.flow.lastVoid.empty(), "4 ... and what changed is told, " + std::to_string(how) + ": " + std::to_string(Voided(s.Total())));
				s.game.CheckFrame("4 after such changes");
			}
		}
		{
			Scene o(66, { MakeLight(0, 0) });  // an object that was not handed over when the light was recorded, and is now: its shadow is missing
			o.Run(100);
			g_unseen = o.Still(0);
			o.game.place = 1;
			o.game.lights[0].eye[1] += 1.0f;
			o.Run(200);
			Check(o.game.errors.empty() && o.game.flow.UsesKeptMap(o.Of(0)), "4 an object the light does not reach");
			g_unseen = nullptr;
			while (!o.Total().unexplained && o.game.now < 1000.0)
				o.Run(1);
			Check(o.game.errors.size() == 1 && o.Total().unexplained == 1, "4 a shadow that is missing is told");
			o.Run(1);
			for (int i = 0; i < 100; ++i)
				o.game.CheckFrame("4 and it is there from then on");
		}
		{
			Scene c(65, { MakeLight(0, 0) });  // a node the walk turned back at when the light was recorded, and does not any more
			g_closed = Get<const void*>(c.Casting(0), 0x30);
			c.Run(200);
			Check(c.game.errors.empty() && c.game.flow.UsesKeptMap(c.Of(0)), "4 a node the walk turns back at");
			g_closed = nullptr;
			while (!c.Total().unexplained && c.game.now < 1000.0)
				c.Run(1);
			Check(c.game.errors.size() == 1 && c.game.errors[0].find("1 nodes' children") != std::string::npos, "4 going on below it is told");
			c.Run(1);
			for (int i = 0; i < 100; ++i)
				c.game.CheckFrame("4 and what is below it is there from then on");
		}
		{
			Scene s(62, { MakeLight(0, 0) });  // the light goes away between the count and the answer
			s.Run(100);
			++Get<Buffer*>(Get<void*>(s.Still(0), 0x138), 0)->version;
			const auto rounds = s.Total().rounds;
			while (s.game.flow.gpu.waiting[SoftGpu::kRound] <= 0 && s.game.now < 1000.0)
				s.Run(1);
			const auto light = std::exchange(s.game.lights, {});
			s.Run(10);
			Check(s.Total().unexplained == 1 && s.Total().rounds == rounds && s.game.errors.size() == 1, "4 a difference counts though its light is gone");
			Scene r(64, { MakeLight(0, 0), MakeLight(1, 0) });  // it is still there, and drawn the game's way from now on
			r.Run(100);
			while (r.game.flow.gpu.waiting[SoftGpu::kRound] <= 0 && r.game.now < 1000.0)
				r.Run(1);
			const auto passed = r.Total().rounds;
			const auto refused = r.game.lights[r.Of(0).triedAt > r.Of(1).triedAt ? 0 : 1];
			for (int i = 0; i < 4000; ++i) {
				r.game.refused = refused.id;
				r.Run(1);
			}
			Check(r.Total().rounds > passed + 1, "4 a light that is refused for good does not hold up the others: " + std::to_string(r.Total().rounds - passed));
			Scene n(67, { MakeLight(0, 0) });  // the light has moved when the answer comes: that round is not one of its new record's
			n.Run(60);
			const auto before = n.Total().rounds;
			while (n.game.flow.gpu.waiting[SoftGpu::kRound] <= 0 && n.game.now < 1000.0)
				n.Run(1);
			n.game.lights[0].eye[1] += 1.0f;
			for (int i = 0; i < 5; ++i) {
				n.Run(1);
				Check(n.Of(0).Rounds() == 0, "4 a new record has passed no round yet");
			}
			Check(n.Total().rounds == before + 1, "4 the round itself has passed");
			Scene t(63, { MakeLight(0, 0) });
			t.Run(100);
			t.game.flow.gpu.noJoin = true;
			auto* shape = t.Still(0);
			t.game.flow.gpu.waiting[SoftGpu::kJoins] = 0;
			while (t.game.flow.gpu.waiting[SoftGpu::kJoins] <= 0) {
				Put(shape, 0x80, Get<float>(shape, 0x80) + 0.1f);
				t.Run(1);
			}
			const bool lacks = t.game.flow.gpu.counts[SoftGpu::kJoins].inSlice != 0;
			Check(lacks, "4 there is something to find");
			t.game.lights.clear();
			t.Run(10);
			Check(t.Total().unexplained == 1, "4 so does a join");
		}
		{
			Scene s(61, { MakeLight(0, 0) });
			s.Run(100);
			g_unseen = s.Still(0);
			while (!s.Total().unexplained && s.game.now < 1000.0)
				s.Run(1);
			Check(s.game.errors.size() == 1 && s.Total().failures == 0 && s.game.flow.UsesKeptMap(s.Of(0)), "4 once: counted and logged, and the light goes on");
			s.Run(1);
			Check(s.game.errors.size() > 1 && s.game.errors[1].find("'shape'") != std::string::npos && s.game.flow.lastUnexplained.find("'shape'") != std::string::npos, "4 and the object is named");
			// The light goes away for longer than it is remembered: the count does not start again.
			const auto light = s.game.lights;
			s.game.lights.clear();
			s.Run(1000);
			Check(!s.game.flow.Find(IdOf(light[0])) && s.Total().unexplained == 1, "4 the count outlives the light");
			s.game.lights = light;
			const auto* const unseen = std::exchange(g_unseen, nullptr);
			do
				s.Run(1);
			while (s.Of(0).why != Reason::kCount);
			s.Run(40);  // long enough for a round to pass: the next ones count anew
			g_unseen = unseen;
			while (!s.Total().failures && s.game.now < 1000.0)
				s.Run(1);
			Check(s.Total().unexplained == 4 && s.Total().rounds >= 1 && s.Total().failures == 1, "4 the third in a row: the game's way");
			s.Run(2);
			Check(s.Of(0).why == Reason::kFailedCheck, "4 ... from then on");
			s.game.CheckFrame("4 and the map is right after that");
			g_unseen = nullptr;
		}
		std::printf("4 the self-check: passes, finds, is not fooled, is not held up\n");
	}

	// ---- 5. reasons, maps, turns --------------------------------------------------------------------------------------------------------------------

	void Order()
	{
		{
			std::vector<Light> four;
			for (int i = 0; i < 4; ++i)
				four.push_back(MakeLight(i, i % 2 * 2));
			Scene s(11, four);
			int most = 0;
			for (int i = 0; i < 120; ++i) {
				const auto whole = s.Total().wholeMaps;
				const auto kept = s.Total().keptFrames;
				int recorded = 0;
				std::vector<Lights::Cache::State> before;
				for (int l = 0; l < 4 && i; ++l)
					before.push_back(s.Of(l).cache.Now());
				s.game.Frame();
				for (int l = 0; l < 4 && i; ++l)
					recorded += before[static_cast<std::size_t>(l)] == Lights::Cache::State::kPlain && s.Of(l).cache.Now() == Lights::Cache::State::kWatching;
				most = std::max(most, recorded + static_cast<int>(s.Total().wholeMaps - whole));
				Check(s.Total().keptFrames - kept <= 4, "5 frames are counted once");
			}
			Check(most == 1 && s.game.flow.Look().lights == 4, "5 one light at a time begins");
			Check(s.Total().plain[static_cast<std::size_t>(Reason::kWaitsTurn)] > 0 && s.Total().plain[static_cast<std::size_t>(Reason::kNewLight)] > 0, "5 the others wait");
			const auto& p = s.Total().plain;
			Check(p[static_cast<std::size_t>(Reason::kViewChanges)] == 0 && p[static_cast<std::size_t>(Reason::kContradicted)] == 0, "5 and nothing else is said");
			const int made = s.game.flow.gpu.made;
			s.game.flow.gpu.size = 128;  // the engine's maps are of another size now
			s.game.CheckFrame("5 another size");
			s.Run(120);
			Check(s.game.flow.gpu.made >= made + 4 && s.game.flow.Look().lights == 4, "5 kept maps of another size are made anew");
			s.game.CheckFrame("5 after that");
			s.game.lights.resize(1);
			s.Run(600);  // the maps of the others are free now
			s.game.flow.gpu.size = 32;
			for (int i = 1; i < 4; ++i)
				s.game.lights.push_back(MakeLight(i, 0));
			for (int i = 0; i < 50; ++i)
				s.game.CheckFrame("5 yet another size");
			Check(s.game.flow.Look().lights == 4 && s.game.flow.Look().maps <= 5, "5 free maps of another size are given back, not tried");
		}
		{
			Scene s(12, { MakeLight(0, 0) });
			s.game.flow.gpu.noMemory = true;
			s.Run(200);
			Check(s.Of(0).why == Reason::kNoMemory, "5 no memory");
			s.game.flow.gpu.noMemory = false;
			s.Run(5);
			Check(s.Of(0).why == Reason::kCount, "5 and then some");
			++s.game.rooms;
			s.game.Frame();
			Check(s.Of(0).why == Reason::kRoomsChange, "5 a door");
			s.Run(100);
			s.game.lights[0].eye[1] += 1.0f;
			s.game.Frame();
			Check(s.Of(0).why == Reason::kViewChanges, "5 a move");
			s.Run(100);
			auto& entry = s.Of(0);
			for (const Reason why : { Reason::kOff, Reason::kNotInstalled, Reason::kOtherScene, Reason::kUnreadable }) {
				s.game.flow.BeginFrame(s.game.now += 0.02, &s, false);
				s.game.flow.Refuse(&s.game.flow.See(IdOf(s.game.lights[0])), why);
				Check(entry.why == why && !s.game.flow.UsesKeptMap(entry) && entry.cache.Now() == Lights::Cache::State::kPlain, "5 refused");
				s.game.Frame();
				Check(entry.why == Reason::kResumed, "5 and for a while after it");
				s.Run(100);
				Check(entry.why == Reason::kCount, "5 and then not any more");
			}
			// Walked and not drawn, in a frame that was to change the kept map.
			auto* f = Get<Memory*>(Get<const void*>(s.Casting(0), 0x128), 0x60);
			Put(f, 0x130, 0.5f);
			Lights::Request request;
			std::memset(&request.key, 0, sizeof(request.key));
			const auto& light = s.game.lights[0];
			std::copy_n(light.eye, 3, request.key.eye);
			request.key.radius = light.radius, request.key.kind = light.kind, request.key.rooms = s.game.rooms;
			const LightShadow::Roots<const void*> roots{ { s.world.root } };
			request.roots = &roots;
			s.game.flow.BeginFrame(s.game.now += 0.02, &s, false);
			auto& seen = s.game.flow.See(IdOf(light));
			std::vector<const void*> shapes;
			Check(s.game.flow.Prepare(IdOf(light), seen, request) == Lights::Walk::kRecorded, "5 walked");
			do
				WalkAll(s.world, light, &s.game.flow, shapes);
			while (s.game.flow.AfterWalk(IdOf(light), seen) != Lights::Walk::kDone);
			s.game.Frame();
			Check(entry.why == Reason::kNotDrawn, "5 not drawn");
			s.Run(100);
			s.game.CheckFrame("5 after that too");
		}
		{
			Scene s(13, { MakeLight(0, 0), MakeLight(1, 0) });
			s.Run(100);
			const auto one = s.game.lights[1];
			s.game.lights.pop_back();
			auto* buffer = Get<Buffer*>(Get<void*>(s.Still(0), 0x138), 0);
			s.Run(3);
			++buffer->version;
			RewrittenResources::Note(buffer);
			s.Run(3);
			s.game.lights.push_back(one);
			s.game.Frame();
			Check(s.Of(1).why == Reason::kMissedWrites, "5 a light that was away while a mesh was rewritten");
			s.game.CheckFrame("5 and its map is right");
		}
		{
			Scene s(14, { MakeLight(0, 2) });  // decals, from the engine's side
			auto* decals = s.world.Node(g_decal);
			auto* holder = s.world.Node();
			auto* fade = s.world.Node(g_fade);
			s.world.Attach(s.world.homes[1], decals);
			s.world.Attach(decals, holder);
			s.world.Attach(holder, fade);
			auto* mark = s.world.Shape(3, 5, 5, 30, fade);
			s.world.Attach(fade, mark);
			g_effects[decals] = { mark };
			s.world.Bounds(s.world.root);
			for (int i = 0; i < 1000; ++i)
				s.game.CheckFrame("5 decals");
			Check(s.Total().keptFrames > 950, "5 decals do not take the kept map away");
		}
		{
			World world(15);  // what never can be still is counted by shape, each with its reason; what hands over nothing is not counted
			world.Build(5, 3);
			Game game(world);
			game.lights = { MakeLight(0, 2) };
			auto* const fade = world.Node(g_fade);
			world.Attach(world.homes[1], fade);
			for (const Table* table : { &g_decal, &g_billboard, &g_strange }) {
				auto* node = world.Node(*table);
				world.Attach(fade, node);
				for (int i = 0; i < 2; ++i) {
					auto* shape = world.Shape(3, 5, 5, 30, fade);
					world.Attach(node, shape);
					if (table == &g_decal)
						g_effects[node].push_back(shape);
				}
				world.Attach(fade, world.Node(g_strange));  // as a light or a camera: nothing below it
			}
			world.Bounds(world.root);
			for (int i = 0; i < 100; ++i)
				game.CheckFrame("5 what is never still");
			const auto look = game.flow.Look();
			Check(look.unkept[EngineScene::kOwnWalk] == 4 && look.unkept[EngineScene::kBillboard] == 2 && look.moving == 0 && look.lights == 1, "5 shapes that never are still are counted one by one");
		}
		{
			std::vector<Light> seven;
			for (int i = 0; i < 7; ++i)
				seven.push_back(MakeLight(i, 0));
			Scene s(16, seven);
			s.Run(300);
			Check(s.game.flow.Look().lights == 6 && s.game.flow.Look().plain[static_cast<std::size_t>(Reason::kNoFreeMap)] == 1, "5 all maps are in use: that is what is said");
			const auto first = s.game.lights;
			s.game.lights.resize(1);
			s.game.lights.push_back(MakeLight(8, 0));
			do
				s.Run(2);
			while (s.game.flow.Look().lights < 2 && s.game.now < 200.0);
			Check(s.game.flow.Look().lights == 2, "5 another light gets the map of one that is not drawn");
			s.game.lights = first;
			s.game.lights.resize(6);
			s.Run(1);
			Check(s.game.flow.Look().plain[static_cast<std::size_t>(Reason::kMapTaken)] == 1, "5 and that one says so when it is back");
		}
		std::printf("5 reasons, maps and turns\n");
	}

	/// Meshes and textures are held once for all shapes, for as long as one of them needs them.
	void Held()
	{
		using Resources = RecordedResources;
		World world(22);
		EngineScene scene;
		auto* const fade = world.Node(g_fade);
		auto* const one = world.Shape(3, 0, 0, 30, fade);
		auto* const two = world.Shape(3, 9, 0, 30, fade);
		auto* const mesh = Get<Memory*>(one, 0x138);
		Put(two, 0x138, mesh);
		auto* const buffer = Get<Buffer*>(mesh, 0);
		Check(buffer->references == 1 && !Resources::Has(buffer), "3 nobody holds a mesh");
		RewrittenResources::Note(buffer);
		RewrittenResources::Take();
		Check(!RewrittenResources::Any(), "3 a write to it is nothing to anybody");
		{
			EngineScene::ShapeState first, second;
			scene.Read(one, first);
			scene.Read(two, second);
			Check(buffer->references == 2 && Resources::Has(buffer), "3 two shapes hold it once");
			Check(first.extent && first.extent == second.extent, "3 and measure it once");
			Put(two, 0x15A, std::uint16_t{ 7 });
			scene.Read(two, second);
			Check(first.extent != second.extent && second.extent->vertices == 7 && Resources::ExtentOf(buffer, 7) == second.extent && Resources::ExtentOf(buffer, kVertices) == first.extent &&
					  !Resources::ExtentOf(buffer, 8),
				"3 a part of it is measured by itself");
			first = {};
			Check(buffer->references == 2 && Resources::Has(buffer), "3 one shape still holds it");
			RewrittenResources::Note(buffer);
			RewrittenResources::Take();
			Check(RewrittenResources::Has(buffer), "3 a write to it counts");
			EngineScene::ShapeState moved = std::move(second);
			Check(buffer->references == 2, "3 wherever the state goes");
		}
		Check(buffer->references == 1 && !Resources::Has(buffer), "3 then nobody does");
		RewrittenResources::Forget();
		{
			auto* const other = world.Shape(3, 0, 0, 30, fade);  // measured, given back, and read again: nothing of the last time is left
			auto* const vertices = Get<Buffer*>(Get<void*>(other, 0x138), 0);
			EngineScene::ShapeState state;
			scene.Read(other, state);
			EngineScene::NewFrame();
			EngineScene::Measure(other, state);
			Check(EngineScene::Measured(state), "3 measured before");
			state = {};
			scene.Read(other, state);
			Check(!EngineScene::Measured(state) && vertices->references == 2, "3 a mesh that comes to an address is measured anew");
		}
		std::vector<EngineScene::ShapeState> many(3000);  // more than are kept for later
		for (auto& state : many)
			scene.Read(world.Shape(3, 0, 0, 30, fade), state);
		many.erase(many.begin() + 5, many.end());
		EngineScene::NewFrame();
		EngineScene::ShapeState state;
		scene.Read(one, state);
		Check(many[4].extent == Resources::ExtentOf(many[4].look.vertices, kVertices) && Resources::Has(many[4].look.vertices) && buffer->references == 2, "3 what is used stays");
		RewrittenResources::Forget();
	}

	/// The camera turns away from a light and back, while the game writes to many things that are in no record.
	void ThereAndBack()
	{
		World world(21);
		world.Build(1500);
		g_preprocess = false;
		Game game(world);
		game.lights = { MakeLight(0, 0), MakeLight(1, 2) };
		for (int i = 0; i < 100; ++i)
			game.Frame();
		Heap others;
		for (int i = 0; i < 400; ++i)
			others.NewBuffer();
		const auto both = game.lights;
		auto& away = *game.flow.Find(IdOf(both[1]));
		Check(game.flow.UsesKeptMap(away), "5 both lights have their kept maps");
		const auto restarts = away.cache.restarts, whole = game.flow.total.wholeMaps;
		int returns = 0, kept = 0;
		for (int turn = 0; turn < 40; ++turn) {
			for (int i = 0; i < 10; ++i) {
				game.lights = { both[0] };
				if (i >= 5)
					game.lights.push_back(both[1]);
				for (int n = 0; n < 50; ++n)
					RewrittenResources::Note(others.buffers[static_cast<std::size_t>(world.I(400))].get());
				game.Frame();
				if (i == 5)
					++returns, kept += game.flow.UsesKeptMap(away);
			}
		}
		std::printf("5 a light came back %d times: %d times to its kept map; its record was made anew %u times, %u maps drawn whole\n", returns, kept, away.cache.restarts - restarts,
			game.flow.total.wholeMaps - whole);
		Check(kept == returns && away.cache.restarts == restarts && game.flow.total.wholeMaps == whole, "5 a light that comes back has its record and its map");
		game.CheckFrame("5 after all that");
		RewrittenResources::Forget();
	}

	// ---- 7. cells with rooms ------------------------------------------------------------------------------------------------------------------

	/// BSCompoundFrustum as the engine leaves it: what it writes, among what was there before.
	struct Volume
	{
		struct Test
		{
			std::uint32_t kind, planes, yes, no;
		};
		std::vector<Test> tests;
		std::vector<std::pair<std::uint32_t, std::array<std::array<float, 4>, 6>>> groups;  // which planes are on; all
		std::uint32_t first = 0;
		std::uint8_t all = 0, linked = 1;

		std::vector<std::uint8_t> head, testBytes, groupBytes;
		const void* Write(std::mt19937& a_rng)
		{
			const auto rubbish = [&a_rng](std::vector<std::uint8_t>& o_bytes, std::size_t a_size) {
				o_bytes.resize(a_size);
				for (auto& byte : o_bytes)
					byte = static_cast<std::uint8_t>(a_rng());
			};
			std::vector<std::array<std::uint32_t, 3>> words;
			std::vector<int> written;  // how many of each entry's three numbers
			for (const auto& test : tests) {
				const bool jumps = test.kind == 7 || test.kind == 8;
				words.push_back({ test.kind, test.yes, test.no });
				written.push_back(jumps && linked ? 3 : 1);
				if (jumps)
					words.push_back({ test.planes }), written.push_back(1);
			}
			const auto count = static_cast<std::uint32_t>(words.size());
			for (const std::uint32_t end : { 1u, 2u, 3u })
				words.push_back({ end }), written.push_back(1);
			rubbish(testBytes, (words.size() + 5) * 12);
			for (std::size_t i = 0; i < words.size(); ++i)
				std::memcpy(testBytes.data() + i * 12, words[i].data(), static_cast<std::size_t>(written[i]) * 4);
			rubbish(groupBytes, (groups.size() + 2) * 0x70);
			for (std::size_t g = 0; g < groups.size(); ++g) {
				Put(groupBytes.data(), g * 0x70 + 0x60, groups[g].first);
				for (std::size_t p = 0; p < 6; ++p)
					if (groups[g].first >> p & 1)
						Put(groupBytes.data(), g * 0x70 + p * 16, groups[g].second[p]);
			}
			rubbish(head, 0xC8);
			Put(head.data(), 0x00, groupBytes.data()), Put(head.data(), 0x10, static_cast<std::uint32_t>(groups.size() + 2));
			Put(head.data(), 0x18, testBytes.data()), Put(head.data(), 0x28, static_cast<std::uint32_t>(words.size() + 5));
			Put(head.data(), 0xB8, static_cast<std::uint32_t>(groups.size())), Put(head.data(), 0xBC, count);
			Put(head.data(), 0xC0, first), Put(head.data(), 0xC4, all), Put(head.data(), 0xC5, linked);
			return head.data();
		}
	};
	Volume AnyVolume(std::mt19937& a_rng)
	{
		Volume v;
		const auto pick = [&a_rng](std::uint32_t a_count) { return static_cast<std::uint32_t>(a_rng() % a_count); };
		for (std::uint32_t g = pick(8) ? 1 + pick(3) : 8 + pick(3); g > 0; --g) {
			auto& group = v.groups.emplace_back(1 + pick(63), std::array<std::array<float, 4>, 6>{});
			for (auto& plane : group.second)
				for (auto& number : plane)
					number = static_cast<float>(pick(1000)) * 0.01f;
		}
		v.tests.push_back({ 5, 0, 0, 0 });
		for (std::uint32_t i = 0; i < v.groups.size(); ++i) {
			v.tests.push_back({ 7 + pick(2), i, pick(20), pick(20) });
			v.tests.push_back({ 4 + pick(3), 0, 0, 0 });
		}
		v.first = 1;
		return v;
	}

	void Volumes()
	{
		std::mt19937 rng(5);
		int changed = 0;
		for (int round = 0; round < 3000; ++round) {
			Volume v = AnyVolume(rng);
			v.linked = round % 4 != 0;
			const auto hash = EngineScene::VolumeHash(v.Write(rng));
			for (int i = 0; i < 4; ++i)
				Check(EngineScene::VolumeHash(v.Write(rng)) == hash, "7 what the engine did not write says nothing");
			const auto differs = [&](const char* a_what, auto&& a_change) {
				Volume other = v;
				a_change(other);
				Check(EngineScene::VolumeHash(other.Write(rng)) != hash, std::string("7 a volume that differs is another one: ") + a_what);
				++changed;
			};
			const std::size_t test = 1 + rng() % v.groups.size() * 2, group = v.tests[test].planes;
			differs("the kind of test", [&](Volume& o) { o.tests[test].kind ^= 15; });
			differs("a test more", [&](Volume& o) { o.tests.push_back({ 7, 0, 1, 2 }); });
			differs("all of it", [&](Volume& o) { o.all ^= 1; });
			differs("which planes are on", [&](Volume& o) { o.groups[group].first ^= 1u << rng() % 6; });
			const int plane = std::countr_zero(v.groups[group].first);
			differs("a plane", [&](Volume& o) { o.groups[group].second[static_cast<std::size_t>(plane)][rng() % 4] += 0.01f; });
			if (v.groups.size() > 1)
				differs("the planes of a test", [&](Volume& o) { o.tests[test].planes = static_cast<std::uint32_t>((group + 1) % v.groups.size()); });
			if (v.linked) {
				differs("where to go on, seen", [&](Volume& o) { o.tests[test].yes ^= 1; });
				differs("where to go on, not seen", [&](Volume& o) { o.tests[test].no ^= 1; });
				Volume none = v, every = v;  // nothing is tested any more: all or nothing
				const auto count = static_cast<std::uint32_t>(v.tests.size() + v.groups.size());
				none.first = count + 1, every.first = count + 2;
				Check(EngineScene::VolumeHash(none.Write(rng)) != EngineScene::VolumeHash(every.Write(rng)), "7 all is not nothing");
			}
			Volume empty = v;
			empty.tests.clear();
			Check(EngineScene::VolumeHash(empty.Write(rng)) == EngineScene::VolumeHash(empty.Write(rng)), "7 no test at all");
		}
		std::printf("7 volumes: %d changes seen\n", changed);
	}

	void Rooms()
	{
		const auto all = [](Scene& a_scene, const char* a_what) {
			const auto now = a_scene.game.flow.Look();
			Check(now.lights == a_scene.game.lights.size() && now.All() == now.lights, std::string("7 the kept maps are in use: ") + a_what + ": " + Lights::Effect(now));
			Check(a_scene.game.errors.empty(), std::string("7 the self-check has nothing to say: ") + a_what);
		};
		const auto run = [](Scene& a_scene, Cell& a_cell, int a_frames, const std::string& a_what) {
			for (int i = 0; i < a_frames; ++i) {
				a_scene.world.Bounds(a_scene.world.root);
				a_cell.Write();
				a_scene.game.CheckFrame("7 " + a_what);
			}
		};
		const std::vector<Light> four = { MakeLight(0, 0), MakeLight(1, 0), MakeLight(2, 0), MakeLight(3, 2) };
		{
			Scene s(80, four);  // twelve rooms, fifteen doors, four lights
			Cell cell(s.world, 12, 0);
			for (std::size_t i = 0; i < s.world.shapes.size(); i += 9)  // some cast nothing
				if (auto* property = Get<Memory*>(s.world.shapes[i], 0x128))
					Put(property, 0x38, Get<std::uint64_t>(property, 0x38) | 4);
			cell.twice = true;
			run(s, cell, 1, "the list is written twice for a light that has just come");
			Check(s.Of(0).starts.roots == 12 + cell.doors.size() + 1 && s.Of(0).starts.again == s.Of(0).starts.roots + cell.doors.size() * 2, "7 what the walk started from is counted");
			run(s, cell, 75, "settling");
			all(s, "a second and a half later");
			s.game.flow.TakeTallies();
			std::size_t drawn = 0, engine = 0;
			for (int i = 0; i < 200; ++i) {
				run(s, cell, 1, "at rest");
				for (std::size_t l = 0; l < four.size(); ++l) {
					std::vector<const void*> shapes;
					s.game.FromScratch(four[l], shapes);
					engine += static_cast<std::size_t>(std::count_if(shapes.begin(), shapes.end(), Casts));
					for (const void* shape : s.game.live[l])
						drawn += Casts(shape), Check(!StillHash(s.world, shape), "7 at rest only what is never still is drawn");
				}
			}
			std::uint32_t cast = 0;
			for (std::size_t l = 0; l < four.size(); ++l) {
				std::vector<const void*> shapes;
				s.game.FromScratch(four[l], shapes);
				std::set<const void*> kept(shapes.begin(), shapes.end());
				std::erase_if(kept, [&](const void* a_shape) { return !Casts(a_shape) || std::find(s.game.live[l].begin(), s.game.live[l].end(), a_shape) != s.game.live[l].end(); });
				const auto& objects = s.Of(static_cast<int>(l)).objects;
				Check(objects.casting == kept.size() && objects.idle > 0, "7 what is said to be cast from the kept map is what the game casts and what is not drawn: " + Lights::Holds(objects, true) + ", " + std::to_string(kept.size()));
				cast += objects.casting;
			}
			const auto tallies = s.game.flow.TakeTallies();
			Check(tallies.size() == 4 && Lights::Effect(tallies) == "in effect for 4 of 4 lights with a shadow map, in more than half of their frames", "7 for every light: " + Lights::Effect(tallies));
			for (const auto& tally : tallies) {
				Check(Lights::Effect(tally.shares) == "in effect in 200 of 200 frames (100.0%)", "7 in every frame");
				cast -= tally.objects.casting;
				Check(tally.objects.casting > 100 && tally.objects.casting > tally.objects.never && !tally.objects.moving && !tally.objects.nested && tally.starts.roots && tally.starts.checkMs == 0.25f, "7 and what its map holds: " + Lights::Holds(tally.objects, true));
			}
			Check(cast == 0, "7 the same as at the moment");
			Check(s.game.flow.Look().nodes > 0 && s.Of(0).starts.again == cell.doors.size() && drawn * 2 < engine, "7 most is not drawn any more");
			std::printf("7 twelve rooms, %zu doors, four lights at rest: %zu draws in a frame, the game's way %zu\n", cell.doors.size(), drawn / 200, engine / 200);
			const auto restarts = s.Of(0).cache.restarts;
			for (int i = 0; i < 300; ++i) {
				if (i % 60 == 10)
					cell.seen[static_cast<std::size_t>(i / 60) * 2] ^= 1;  // the first of the list as well
				if (i % 80 == 5)
					cell.left = true;
				if (i % 7 == 0)
					cell.backwards = !cell.backwards;
				if (i % 90 == 50)
					cell.twice = true;
				run(s, cell, 1, "rooms come and go, in any order");
				all(s, "rooms come and go");
			}
			Check(s.Of(0).cache.restarts == restarts, "7 the records stay when rooms come and go");
			for (int i = 0; i < 200; ++i) {  // a door turns, somebody goes through it, something is dropped there
				auto* door = s.world.lists[cell.doors[3].shared][0];
				for (auto* part : s.world.lists[door])
					if (part && i < 60)
						Put(part, 0x80, static_cast<float>(i) * 0.02f);
				if (i % 90 == 20)
					cell.Cross(*std::find_if(s.world.lists[cell.rooms[5]].begin(), s.world.lists[cell.rooms[5]].end(), [](const Memory* a_thing) { return a_thing != nullptr; }));
				if (i == 100)
					s.world.Attach(cell.rooms[6], s.world.Thing(3));
				run(s, cell, 1, "a door, and who goes through it");
			}
			all(s, "after the door");
			// The main view's walk hides what is always drawn for as long as it takes (1412B8E63, 1412B8F7E..): whoever looks sees now this, now that.
			cell.always = { s.world.lists[cell.outside][0], s.world.lists[cell.rooms[2]][0] };
			run(s, cell, 80, "something is always drawn");
			const auto painted = [&] { return s.Total().parts + s.Total().wholeMaps; };
			const auto before = painted();
			for (int i = 0; i < 200; ++i) {
				for (auto* thing : cell.always)
					if (i % 3)
						Cell::Flip(thing);
				run(s, cell, 1, "what is always drawn is hidden now and then");
				for (const auto& node : s.Of(0).cache.record.Nodes())
					if (std::find(cell.always.begin(), cell.always.end(), node.object) != cell.always.end())
						Check(!node.revisits, "7 nor walked again");
			}
			Check(painted() == before && s.Of(0).cache.record.Nodes()[0].known, "7 nothing is drawn again or looked for because of that");
			all(s, "after that");
		}
		for (unsigned seed = 70; seed < 74; ++seed) {  // a node that only looks at its first two places
			Scene s(seed, { MakeLight(0, 0), MakeLight(1, 2) });
			Cell cell(s.world, 5, 0);
			auto* const node = s.world.Node(g_bsp);
			s.world.Attach(cell.rooms[1], node);
			for (int i = 0; i < 4; ++i)
				s.world.Attach(node, s.world.Thing());
			run(s, cell, 80, "before its children trade places");
			for (int i = 0; i < 200; ++i) {
				auto& list = s.world.lists[node];
				if (i % 8 < 3)
					std::swap(list[static_cast<std::size_t>(s.world.I(4))], list[static_cast<std::size_t>(s.world.I(4))]);
				s.world.Relist(node);
				if (i % 50 == 40)  // for good
					for (int n = 0; n < 60; ++n)
						run(s, cell, 1, "its children stay");
				run(s, cell, 1, "its children trade places");
			}
			all(s, "after that trade");
		}
		for (unsigned seed = 81; seed < 87; ++seed) {  // roots below other roots
			Scene s(seed, { MakeLight(0, 0), MakeLight(1, 2) });
			Cell cell(s.world, 5, 0);
			auto* room = cell.rooms[4];  // an engine's room with a box: walked or not
			Put(room, 0x130, 4);
			auto* box = Get<Memory*>(Get<Memory*>(room, 0x128), 0x18);
			Put(box, 0x1C, 1.0f);
			auto* thing = s.world.lists[room][0];
			run(s, cell, 80, "before something is always drawn");
			cell.always = { thing };
			run(s, cell, 80, "something below a room is always drawn");
			Check(s.Of(0).starts.nested == 1, "7 it is counted");
			all(s, "a root below another");
			Put(box, 0x1C, -1.0f);
			run(s, cell, 80, "its room is not walked any more");
			std::vector<const void*> seen;
			s.game.FromScratch(s.game.lights[1], seen);
			Check(std::any_of(seen.begin(), seen.end(), [&](const void* a_shape) { while (a_shape && a_shape != thing) a_shape = Get<const void*>(a_shape, 0x30); return a_shape != nullptr; }), "7 but that thing is");
			Put(room, 0xF4, Get<std::uint32_t>(room, 0xF4) | 1);
			run(s, cell, 30, "its room is hidden");
			Put(box, 0x1C, 1.0f);
			run(s, cell, 80, "a hidden room is walked if it is listed");
			cell.always.clear();
			run(s, cell, 80, "and not always drawn any more");
			Check(s.Of(0).starts.nested == 0, "7 not counted any more");
			all(s, "after a root below another");
			std::vector<Memory*> shapes;
			for (auto* shape : s.world.shapes)
				if (s.world.InScene(shape) && StillHash(s.world, shape))
					shapes.push_back(shape);
			cell.always = { shapes[3], shapes[10], shapes[20] };  // shapes are roots, too
			run(s, cell, 80, "shapes that are always drawn");
			Check(s.Of(0).starts.nested == 3 && s.game.flow.Look().unkept[EngineScene::kNestedRoot] > 0, "7 shapes below a room are counted");
			Check(s.Of(0).objects.nested + s.Of(1).objects.nested > 0 && s.Of(0).objects.nested <= 3, "7 and told of");
			s.world.Detach(shapes[10]);
			s.world.Attach(s.world.root, shapes[10]);  // it is a root of its own now
			run(s, cell, 1, "a root that hung below another");
			Check(s.Of(0).starts.nested == 2, "7 one less");
			run(s, cell, 80, "a shape that is a root");
			Put(shapes[10], 0xF4, Get<std::uint32_t>(shapes[10], 0xF4) | 1);
			run(s, cell, 80, "a hidden shape that is a root");
			const auto drawnAgain = s.Total().parts + s.Total().wholeMaps;
			for (int i = 0; i < 40; ++i) {
				if (i % 3)
					Cell::Flip(shapes[10]);
				run(s, cell, 1, "a shape that is a root, hidden now and then");
			}
			Check(s.Total().parts + s.Total().wholeMaps == drawnAgain, "7 nothing is drawn again because of that");
			all(s, "roots that are shapes");
		}
		{
			Scene s(88, { MakeLight(0, 2) });  // no entry, and then some
			Cell cell(s.world, 5);
			run(s, cell, 80, "with rooms");
			all(s, "with rooms");
			for (int round = 0; round < 4; ++round) {
				cell.none = !cell.none;
				run(s, cell, 1, "the walk starts from somewhere else");
				Check(s.Of(0).why == Reason::kSceneChanges, "7 nothing is as it was: said");
				run(s, cell, 80, "and goes on so");
				all(s, cell.none ? "from the scene's root" : "from rooms again");
			}
		}
		{
			Scene s(89, { MakeLight(0, 0), MakeLight(1, 2) });  // a fire in a room, the camera moving: the same volumes, made elsewhere every time
			Cell cell(s.world, 5);
			std::vector<Volume> volumes;
			for (int i = 0; i < 5; ++i)
				volumes.push_back(AnyVolume(s.world.rng));
			const auto frames = [&](int a_frames, const char* a_what) {
				for (int i = 0; i < a_frames; ++i) {
					s.game.rooms = 0;
					for (auto& volume : volumes)
						s.game.rooms += EngineScene::VolumeHash(volume.Write(s.world.rng));
					run(s, cell, 1, a_what);
				}
			};
			frames(80, "by a fire");
			const auto restarts = s.Of(1).cache.restarts;
			frames(400, "by a fire, moving");
			Check(s.Of(1).cache.restarts == restarts, "7 a light that sees the same through the doors keeps its map");
			all(s, "by a fire");
			volumes[2].groups[0].first ^= 1;
			frames(1, "a door");
			Check(s.Of(1).why == Reason::kRoomsChange, "7 what it sees through the doors changed: said");
			frames(80, "after a door");
			all(s, "after a door");
		}
		for (unsigned seed = 90; seed < 94; ++seed) {
			Scene s(seed, { MakeLight(0, 0), MakeLight(1, 2) });  // another cell is loaded where this one was
			std::optional<Cell> cell;
			cell.emplace(s.world, 5);
			for (int load = 0; load < 4; ++load) {
				run(s, *cell, 80, "in a cell");
				all(s, "in a cell");
				const auto old = s.world.lists[s.world.root];
				for (auto* node : old)
					if (node) {
						s.world.Detach(node);
						s.world.Free(node);
					}
				cell.reset();
				s.world.homes.clear();
				s.world.written.clear();
				s.world.Build(40);
				cell.emplace(s.world, 5);
				run(s, *cell, 1, "a cell where another one was");
				Check(s.Of(0).why == Reason::kSceneChanges, "7 another cell: said");
			}
		}
	}

	/// What the caller decides before it asks for anything, and what it says.
	void Callers()
	{
		Standing all;
		Check(Refusal(all) == Reason::kCount, "5 nothing is wrong with a light");
		all = StandingOf(true, true, 0, false, true, true);
		Check(Refusal(all) == Reason::kCount, "5 a light of the world");
		Check(Refusal(StandingOf(true, true, 1, false, true, true)) == Reason::kOtherScene && Refusal(StandingOf(true, true, 0, true, true, true)) == Reason::kOtherScene, "5 a menu's scene, by its number or by the objects it is walked with");
		Check(Refusal(StandingOf(true, true, 0, false, false, true)) == Reason::kNewLight && Refusal(StandingOf(true, true, 0, false, true, false)) == Reason::kUnreadable, "5 not in the list; not known");
		Check(Refusal(StandingOf(true, false, 0, false, true, true)) == Reason::kOff && Refusal(StandingOf(false, true, 0, false, true, true)) == Reason::kNotInstalled, "5 off; not there");
		all = { .installed = false, .enabled = false, .otherScene = true, .listed = false, .readable = false };
		Check(Refusal(all) == Reason::kNotInstalled, "5 not installed");
		all.installed = true;
		Check(Refusal(all) == Reason::kOff, "5 switched off");
		all.enabled = true;
		Check(Refusal(all) == Reason::kOtherScene, "5 a menu's light: it is in no list and nothing is known of it");
		all.otherScene = false;
		Check(Refusal(all) == Reason::kNewLight, "5 one that has just come");
		all.listed = true;
		Check(Refusal(all) == Reason::kUnreadable, "5 one that cannot be read");
		{
			Lights::Shares shares;
			Check(Lights::Effect(shares) == "no light", "5 no light: said");
			shares.kept = 1;
			shares.plain[static_cast<std::size_t>(Reason::kRoomsChange)] = 2;
			shares.plain[static_cast<std::size_t>(Reason::kWatching)] = 1;
			shares.plain[static_cast<std::size_t>(Reason::kOtherScene)] = 100;
			Check(Lights::Effect(shares) == "in effect in 1 of 4 frames (25.0%), rooms_change 2 (50.0%), watching 1 (25.0%)", "5 how often: said, without the lights of menus: " + Lights::Effect(shares));
			shares.plain[static_cast<std::size_t>(Reason::kRoomsChange)] = 3;
			Check(Lights::Effect(shares).find("rooms_change 3 (60.0%, MORE THAN HALF)") != std::string::npos, "5 a reason that is the rule: said so");
			Lights::Now some;
			some.lights = 3;
			some.plain[static_cast<std::size_t>(Reason::kOff)] = 1;
			Check(Lights::Effect(some) == "in effect for 3 of 4 lights with a shadow map", "5 how many: said");
		}

		{
			Scene s(69, { MakeLight(0, 0), MakeLight(1, 2) });  // why a light is not in effect, counted for each; what is told of one that is refused; of one that is gone
			s.game.flow.nameOf = [](const Nothing&) { return std::string("a light"); };
			s.Run(100);
			auto told = s.game.flow.TakeTallies();
			Check(told.size() == 2 && told[0].name == "a light" && told[0].shares.kept + told[0].shares.plain[static_cast<std::size_t>(Reason::kNewLight)] + told[0].shares.plain[static_cast<std::size_t>(Reason::kWatching)] +
						  told[0].shares.plain[static_cast<std::size_t>(Reason::kWaitsTurn)] == 100, "5 every frame of a light is counted, with its reason");
			Check(s.game.flow.TakeTallies().empty(), "5 once");
			s.game.refused = s.game.lights[0].id;
			s.Run(30);
			Check(s.Of(0).starts.roots == 0 && s.Of(1).starts.roots == 1, "5 nothing is told of a walk that was not looked at");
			s.game.refused = nullptr;
			s.game.unreadable = true;
			s.Run(5);
			s.game.unreadable = false;
			told = s.game.flow.TakeTallies();
			Check(told.size() == 2 && told[0].shares.plain[static_cast<std::size_t>(Reason::kOff)] == 30 && told[0].shares.plain[static_cast<std::size_t>(Reason::kUnreadable)] == 5 && told[0].shares.kept == 0 &&
					  told[1].shares.plain[static_cast<std::size_t>(Reason::kUnreadable)] == 5 && told[1].shares.kept == 30, "5 the reasons of each light");
			Check(told[0].objects.casting + told[0].objects.idle + told[0].objects.never == 0 && told[1].objects.casting > 0, "5 what a map held before that is not told of a light that had none since");
			Check(s.Of(1).objects.casting == 0 && Lights::Holds(told[0].objects, told[0].shares.kept != 0) == "no kept map", "5 but that there is none");
			Check(Lights::Effect(told) == "in effect for 1 of 2 lights with a shadow map, in more than half of their frames", "5 how many: " + Lights::Effect(told));
			s.Run(100);
			const auto one = s.game.lights[1];
			s.game.lights.pop_back();
			s.Run(600);  // light 1 is forgotten
			Check(!s.game.flow.Find(IdOf(one)), "5 it is gone");
			told = s.game.flow.TakeTallies();
			Check(told.size() == 2 && Lights::Effect(told).starts_with("in effect for 2 of 2"), "5 a light that is gone is told of all the same: " + Lights::Effect(told));
			s.Run(10);
			s.game.flow.Renew(s.Of(0));
			Check(s.Of(0).shares.All() == 0 && s.Of(0).objects.casting == 0 && s.Of(0).objects.idle == 0 && s.game.flow.TakeTallies().size() == 1, "5 so is one another light has the address of");
			Lights::Objects objects{ 10, 90, 1, 12, 3 };
			Check(Lights::Holds(objects, true) == "10 objects cast from the kept map (90 more cast nothing), 13 drawn every frame (1 moving or just moved, 3 nested_root), MOST ARE DRAWN EVERY FRAME", "5 a kept map that is not of much use: " + Lights::Holds(objects, true));
			objects.never = 9;
			Check(Lights::Holds(objects, true) == "10 objects cast from the kept map (90 more cast nothing), 10 drawn every frame (1 moving or just moved, 3 nested_root)", "5 one that is: " + Lights::Holds(objects, true));
			for (const std::uint32_t kept : { 1u, 10u, 15u, 16u }) {  // of 30 frames
				std::vector<Lights::Tally> tally(1);
				tally[0].shares.kept = kept;
				tally[0].shares.plain[static_cast<std::size_t>(Reason::kRoomsChange)] = 30 - kept;
				Check(Lights::Effect(tally).starts_with(kept == 16 ? "in effect for 1 of 1" : "in effect for 0 of 1"), "5 now and then is not in effect: " + Lights::Effect(tally));
			}
		}
		{
			Scene s(68, { MakeLight(0, 2) });  // shapes whose fade node is not above them are named
			auto* const elsewhere = s.world.Node(g_fade);
			auto* const fade = s.world.AnyNode(g_fade);
			for (int i = 0; i < 3; ++i)
				s.world.Attach(fade, s.world.Shape(3, 0, 0, 30, elsewhere));
			s.world.Bounds(s.world.root);
			s.Run(150);
			std::uint32_t named = 0;
			for (const auto& [name, count] : s.Of(0).named)
				named += count, Check(name.find("'shape' < 'node'") != std::string::npos, "5 by their names: " + name);
			Check(named == 3 && s.game.flow.Look().unkept[EngineScene::kForeignFade] == 3, "5 all of them: " + std::to_string(named));
		}

		Scene s(70, { MakeLight(0, 0) });
		s.Run(100);
		const auto menu = static_cast<std::size_t>(Reason::kOtherScene);
		s.game.flow.Refuse(nullptr, Reason::kOtherScene);
		s.game.flow.Refuse(nullptr, Reason::kOtherScene);
		Check(s.game.flow.Look().plain[menu] == 2 && s.Total().plain[menu] == 2 && s.game.flow.Look().lights == 1, "5 lights of a menu are counted");
		s.Run(1);
		Check(s.game.flow.Look().plain[menu] == 2, "5 in the next frame too");
		s.Run(1);
		Check(s.game.flow.Look().plain[menu] == 0, "5 and not when they are gone");

		Lights::Stats stats;
		Lights::Now now;
		Check(Lights::Report(stats, now, "why", true) == "not running (why)", "5 not installed: said");
		Check(Lights::Report(stats, now, "", true).starts_with("not running now (no light"), "5 no light: said");
		now.lights = 1;
		Check(Lights::Report(stats, now, "", true) == "no round finished yet", "5 no round: said");
		stats.rounds = 3;
		Check(Lights::Report(stats, now, "", false).starts_with("not running now (switched off)"), "5 switched off: said");
		Check(Lights::Report(stats, now, "", true) == "3 rounds passed, no difference", "5 passed: said");
		stats.unexplained = 1;
		for (const bool enabled : { true, false })
			Check(Lights::Report(stats, now, "", enabled).find("no difference") == std::string::npos && Lights::Report(stats, now, "", enabled).find("1 INCONSISTENCIES") != std::string::npos,
				"5 an inconsistency: said, whether it runs or not");
	}

	/// Lights whose maps are not drawn (NeedsMap), answers that do not come, a root that hands over a stranger, a map that is in use.
	void Interruptions()
	{
		{
			Scene s(71, { MakeLight(0, 0), MakeLight(1, 2) });
			s.game.mayKeep = false;
			for (int i = 0; i < 200; ++i)
				s.game.CheckFrame("5 no kept map is to be begun");
			Check(s.Total().keptFrames == 0 && s.game.flow.gpu.made == 0, "5 none is begun");
			s.game.mayKeep = true;
			for (int i = 0; i < 100; ++i)
				s.game.CheckFrame("5 now it may");
			Check(s.game.flow.Look().lights == 2, "5 and is");
			for (int round = 0; round < 4; ++round) {  // light 0 needs no map for a while; the marks and the other light stay right
				s.game.undrawn = s.game.lights[0].id;
				s.game.mayKeep = round % 2;
				for (int i = 0; i < 50; ++i) {
					if (i % 7 == 3) {
						auto* const shape = s.Casting(0);
						Put(shape, 0x80, Get<float>(shape, 0x80) + 0.1f);
					}
					s.game.CheckFrame("5 walked and not drawn");
				}
				s.game.undrawn = nullptr;
				s.game.mayKeep = true;
				for (int i = 0; i < 80; ++i)
					s.game.CheckFrame("5 drawn again");
				Check(s.game.flow.Look().lights == 2 && s.game.errors.empty(), "5 and it has its kept map again");
			}
		}
		{
			Scene s(72, { MakeLight(0, 0) });  // walked for the self-check's objects, and not drawn in that frame
			s.Run(200);
			const auto rounds = s.Total().rounds;
			const auto& shapes = s.Of(0).cache.record.Shapes();
			int met = 0;
			for (int i = 0; i < 3000; ++i) {
				s.game.beforeWalk = [&] {
					if (std::any_of(shapes.begin(), shapes.end(), [&](const auto& a_shape) { return a_shape.kind == Lights::Rec::Kind::kStill && a_shape.probeFrame == s.game.flow.Frame(); }))
						s.game.undrawn = s.game.lights[0].id, ++met;
				};
				s.Run(1);
				s.game.beforeWalk = nullptr;
				s.game.undrawn = nullptr;
			}
			Check(met > 3 && s.Total().voided[static_cast<std::size_t>(Void::kNotDrawn)] >= static_cast<std::uint32_t>(met) - 1 && s.Total().rounds == rounds && s.game.errors.empty(),
				"4 a round whose objects were not drawn is void: " + std::to_string(met) + ", " + std::to_string(s.Total().voided[static_cast<std::size_t>(Void::kNotDrawn)]) + ", " + std::to_string(s.Total().rounds) + ", " + std::to_string(s.game.errors.size()));
			s.Run(400);
			Check(s.Total().rounds > rounds && s.game.errors.empty(), "4 and the next one passes");
		}
		for (int how = 0; how < 2; ++how) {  // below a node that is looked at, another thread shows a child, or attaches one, after the comparison
			Scene s(76 + static_cast<unsigned>(how), { MakeLight(0, 0) });
			auto* const fade = s.world.Node(g_fade);
			auto* const node = s.world.Node();
			auto* const shape = s.world.Shape(3, 0, 0, 30, fade);
			const auto flip = [shape] { Put(shape, 0xF4, Get<std::uint32_t>(shape, 0xF4) ^ 1u); };
			s.world.Attach(s.world.homes[1], fade);
			s.world.Attach(fade, node);
			if (!how) {
				s.world.Attach(node, shape);
				flip();
			}
			Put(node, 0xE4, Get<Sphere>(shape, 0xE4)), Put(fade, 0xE4, Get<Sphere>(shape, 0xE4));
			int met = 0;
			for (int i = 0; i < 6000 && met < 3; ++i) {
				bool now = false;
				s.game.beforeWalk = [&] {
					for (const auto& known : s.Of(0).cache.record.Nodes())
						now |= known.object == node && known.kind == Lights::Rec::Kind::kOpen && known.probeFrame == s.game.flow.Frame();
					if (now)
						how ? s.world.Attach(node, shape) : flip();
				};
				s.Run(1);
				s.game.beforeWalk = nullptr;
				if (!now)
					continue;
				++met;
				how ? s.world.Detach(shape) : flip();
				if (how)
					s.world.lists[node].clear(), s.world.Relist(node);
			}
			Check(met == 3 && s.game.errors.empty(), "4 a child that is shown or attached by another thread is no inconsistency: " + std::to_string(met) + ", " + std::to_string(s.game.errors.size()));
		}
		{
			Scene s(73, { MakeLight(0, 0) });
			s.game.flow.gpu.lost = true;
			s.Run(1000);
			Check(s.Total().rounds == 0 && s.game.flow.Look().checked == 0 && s.Total().voided[static_cast<std::size_t>(Void::kNoAnswer)] > 3, "4 an answer that is lost is no passed round");
		}
		{
			Scene s(74, { MakeLight(0, 0) });
			s.Run(1);
			const auto& shapes = s.Of(0).cache.record.Shapes();
			const auto probing = [&] { return std::any_of(shapes.begin(), shapes.end(), [&](const auto& a_shape) { return a_shape.probeFrame == s.game.flow.Frame(); }); };
			while (!probing())
				s.Run(1);
			auto* const stranger = s.world.Shape(3, 5, 5, 30, s.world.Node(g_fade));
			s.game.beforeWalk = [&] { g_intruder = stranger; };
			const auto gone = s.Total().voided[static_cast<std::size_t>(Void::kLightGone)];
			s.Run(1);
			s.game.beforeWalk = nullptr;
			Check(s.Of(0).why == Reason::kContradicted && s.Total().voided[static_cast<std::size_t>(Void::kLightGone)] == gone + 1, "4 a round ends with the record it is about, in the same frame");
			g_intruder = nullptr;
			for (int i = 0; i < 100; ++i)
				s.game.CheckFrame("5 after a stranger");
			Check(s.game.flow.UsesKeptMap(s.Of(0)), "5 the light has a new record");
			g_root = s.world.root, g_stranger = stranger;  // what a node hands over besides its children, be it the first one
			for (int i = 0; i < 100; ++i)
				s.game.CheckFrame("5 the scene's root has a walk of its own");
			Check(s.game.flow.Look().unkept[EngineScene::kOwnWalk] > 0, "5 what comes from there is drawn in every frame");
			g_root = g_stranger = nullptr;
			for (int i = 0; i < 100; ++i)
				s.game.CheckFrame("5 and has it no more");
			Check(s.game.flow.Look().still > 0 && s.game.errors.empty(), "5 then it may be still again");
		}
		{
			std::vector<Light> six;
			for (int i = 0; i < 6; ++i)
				six.push_back(MakeLight(i, 0));
			Scene s(75, six);
			s.Run(300);
			s.game.lights.insert(s.game.lights.begin(), MakeLight(9, 0));  // walked before those that have the maps
			for (int i = 0; i < 100; ++i)
				s.game.CheckFrame("5 a seventh light");
			Check(s.game.flow.Look().lights == 6 && s.Total().plain[static_cast<std::size_t>(Reason::kMapTaken)] == 0 && s.Of(0).why == Reason::kNoFreeMap, "5 the map of a light that is drawn is not taken");
		}
		{
			Scene s(76, { MakeLight(0, 0) });  // it fails its check; another light comes to its address
			s.Run(100);
			++Get<Buffer*>(Get<void*>(s.Still(0), 0x138), 0)->version;
			while (!s.Total().failures && s.game.now < 1000.0)
				s.Run(1);
			s.Run(200);
			Check(s.Of(0).why == Reason::kFailedCheck, "4 a light that failed is drawn the game's way");
			const auto lights = std::exchange(s.game.lights, {});
			s.Run(100);
			s.game.lights = lights;
			s.Run(100);
			Check(s.Of(0).why == Reason::kFailedCheck, "4 also when it was away for a moment");
			s.game.lights.push_back(MakeLight(1, 2));
			s.Run(100);
			Check(s.Of(0).why == Reason::kFailedCheck && s.game.flow.UsesKeptMap(s.Of(1)), "4 and when another one comes");
			s.game.flow.Renew(s.Of(0));
			s.Run(100);
			Check(s.game.flow.UsesKeptMap(s.Of(0)) && s.Total().failures == 1 && s.Total().unexplained == 1, "4 another one at its address is not, and what was found stays counted");
		}
	}

	// ---- 6. lights that go -----------------------------------------------------------------------------------------------------------------------------

	struct Bulb  // NiLight: position and radius
	{
		int references = 0;
		float position = 0.0f, radius = 0.0f;
		static inline std::vector<Bulb*> free;
	};
	struct BulbHold
	{
		Bulb* bulb = nullptr;
		BulbHold() = default;
		explicit BulbHold(Bulb* a_bulb) :
			bulb(a_bulb) { Take(); }
		BulbHold(const BulbHold& a_other) :
			bulb(a_other.bulb) { Take(); }
		BulbHold& operator=(BulbHold a_other)
		{
			std::swap(bulb, a_other.bulb);
			return *this;
		}
		~BulbHold()
		{
			if (bulb && --bulb->references == 0)
				Bulb::free.push_back(bulb);
		}
		explicit operator bool() const { return bulb; }
		bool operator==(const BulbHold& a_other) const { return bulb == a_other.bulb; }

	private:
		void Take() const
		{
			Check(!bulb || std::find(Bulb::free.begin(), Bulb::free.end(), bulb) == Bulb::free.end(), "6 no light that was freed is held");
			if (bulb)
				++bulb->references;
		}
	};
	struct Lamp  // BSShadowLight
	{
		BulbHold light;
		bool freed = false;
	};
	std::vector<Lamp*> g_lamps;  // activeShadowLights
	struct LampEngine
	{
		using Light = Lamp;
		using Hold = BulbHold;
		struct Pose
		{
			float position, radius;
			bool operator==(const Pose&) const = default;
		};
		static Hold Of(Lamp* a_lamp)
		{
			Check(!a_lamp->freed, "6 no light that was freed is looked into");
			return a_lamp->light;
		}
		static Pose Read(const Hold& a_hold) { return { a_hold.bulb->position, a_hold.bulb->radius }; }
		static void Write(const Hold& a_hold, const Pose& a_pose) { a_hold.bulb->position = a_pose.position, a_hold.bulb->radius = a_pose.radius; }
		template <class Visit>
		static void ForEachCurrent(const Visit& a_visit)
		{
			for (auto* lamp : g_lamps)
				a_visit(lamp);
		}
	};
	struct LampUser
	{
		BulbHold niLight;
		float rest = 0.0f;
	};

	void LightsThatGo()
	{
		using Lamps = Flow<EngineScene, Key, SoftGpu, LampUser>;
		std::mt19937 rng(7);
		const auto pick = [&rng](std::size_t a_count) { return static_cast<std::size_t>(rng() % a_count); };
		std::vector<std::unique_ptr<Lamp>> lamps;
		std::vector<std::unique_ptr<Bulb>> bulbs;
		std::vector<Lamp*> freed;
		int number = 0, reused = 0, pinned = 0, strangers = 0;
		const auto make = [&] {  // memory that was freed last is used first
			Bulb* bulb;
			if (!Bulb::free.empty()) {
				bulb = Bulb::free.back();
				Bulb::free.pop_back();
			} else {
				bulbs.push_back(std::make_unique<Bulb>());
				bulb = bulbs.back().get();
			}
			*bulb = { 0, static_cast<float>(++number), 10.0f };
			Lamp* lamp;
			if (!freed.empty()) {
				lamp = freed.back();
				freed.pop_back();
				++reused;
			} else {
				lamps.push_back(std::make_unique<Lamp>());
				lamp = lamps.back().get();
			}
			lamp->freed = false;
			lamp->light = BulbHold(bulb);
			return lamp;
		};
		const auto drop = [&](std::size_t a_index) {
			auto* lamp = g_lamps[a_index];
			g_lamps.erase(g_lamps.begin() + static_cast<std::ptrdiff_t>(a_index));
			lamp->light = {};
			lamp->freed = true;
			freed.push_back(lamp);
		};
		{
			Lamps flow;
			SteadyPins<LampEngine> pins;
			for (int i = 0; i < 4; ++i)
				g_lamps.push_back(make());
			for (int frame = 0; frame < 20000; ++frame) {
				flow.BeginFrame(frame * 0.02, nullptr, false);
				std::set<const Bulb*> atStart;
				for (auto* lamp : g_lamps) {
					auto& user = flow.See(IdOf(flow, lamp)).user;
					if (!(user.niLight == lamp->light))
						user = { lamp->light, lamp->light.bulb->position + 0.5f };
					atStart.insert(lamp->light.bulb);
				}
				for (int n = static_cast<int>(pick(3)); n > 0 && !g_lamps.empty(); --n)
					drop(pick(g_lamps.size()));
				while (g_lamps.size() < 1 + pick(5))
					g_lamps.push_back(make());
				std::map<Bulb*, LampEngine::Pose> before;
				for (auto* lamp : g_lamps)
					before[lamp->light.bulb] = LampEngine::Read(lamp->light);
				LampEngine::Pose pose;
				const auto wanted = [&](const Lamp* a_lamp) -> const LampEngine::Pose* {
					const auto* known = KnownLight(flow, a_lamp);
					pose = { known ? known->user.rest : 0.0f, 20.0f };
					return known ? &pose : nullptr;
				};
				const std::size_t first = pins.Count();
				if (frame % 2)
					pins.Pin(g_lamps[0], wanted);
				pins.PinAll(wanted);
				for (auto* lamp : g_lamps) {
					const auto now = LampEngine::Read(lamp->light), was = before[lamp->light.bulb];
					const bool old = atStart.contains(lamp->light.bulb);
					Check(now == (old ? LampEngine::Pose{ was.position + 0.5f, 20.0f } : was), "6 a light stands steady if it was there at the start of the frame, else as it is");
					(old ? pinned : strangers)++;
				}
				pins.Release(first);
				for (auto* lamp : g_lamps)
					Check(LampEngine::Read(lamp->light) == before[lamp->light.bulb], "6 and then as it was");
				pins.PinAll([&](const Lamp* a_lamp) {
					pose = LampEngine::Read(a_lamp->light);
					return &pose;
				});
				Check(pins.Count() == first, "6 a light that stands there already is not changed");
			}
			while (!g_lamps.empty())
				drop(0);
		}
		Check(pinned > 5000 && strangers > 2000 && reused > 5000, "6 lights went and others came to their addresses");
		std::printf("6 %d lights pinned, %d that came after the start of the frame left alone, %d at the address of one that went\n", pinned, strangers, reused);
	}
}

/// How long a light's comparison and walk take, from the first walk of a new record on. Medians of several lights.
void Bench()
{
	g_images = false;
	for (const int things : { 1600, 3200, 6000 }) {
		World world(1);
		world.Build(things);
		std::map<std::string, std::vector<double>> times;
		std::uint32_t still = 0, nodes = 0;
		for (int light = 0; light < 7; ++light) {
			Game game(world);  // everything is new: no memory has been used
			game.lights = { MakeLight(light, 2) };
			for (const char* first : { "record, new light", "record, same light" }) {
				game.lights[0].eye[1] += 0.01f;
				int kept = 0;
				for (int i = 0; i < 70; ++i) {
					const auto before = game.flow.Find(IdOf(game.lights[0])) ? game.flow.Find(IdOf(game.lights[0]))->cache.Now() : Lights::Cache::State::kPlain;
					game.Frame();
					const auto now = game.flow.Find(IdOf(game.lights[0]))->cache.Now();
					const double ms = game.walked.back();
					if (now == Lights::Cache::State::kPlain)
						times["plain"].push_back(ms);
					else if (before == Lights::Cache::State::kPlain)
						times[first].push_back(ms);
					else if (now == Lights::Cache::State::kKept)
						times[!kept ? "first kept" : kept < 5 ? "next four" : "steady"].push_back(ms), ++kept;
				}
			}
			const auto counts = game.flow.Look();
			still = counts.still, nodes = counts.nodes;
			RewrittenResources::Forget();
		}
		std::printf("%u still, %u nodes:", still, nodes);
		for (auto& [what, all] : times) {
			std::sort(all.begin(), all.end());
			std::printf("  %s %.2f (max %.2f)", what.c_str(), all[all.size() / 2], all.back());
		}
		std::printf(" ms\n");
	}
}

/// Four lights that reach the same things in a cell with rooms, at rest: the comparisons of a frame, and with the walks.
void BenchRooms()
{
	for (const int things : { 1000, 1600, 3200 }) {
		World world(2);
		world.Build(things);
		const Cell cell(world);
		Game game(world);
		game.lights = { MakeLight(0, 2), MakeLight(1, 2), MakeLight(2, 2), MakeLight(3, 2) };
		std::vector<double> check, all;
		for (int i = 0; i < 400; ++i) {
			game.prepared.clear(), game.walked.clear();
			game.Frame();
			if (i < 150)
				continue;
			check.push_back(std::accumulate(game.prepared.begin(), game.prepared.end(), 0.0));
			all.push_back(std::accumulate(game.walked.begin(), game.walked.end(), 0.0));
		}
		std::sort(check.begin(), check.end());
		std::sort(all.begin(), all.end());
		const auto now = game.flow.Look();
		std::printf("four lights in twelve rooms, %s, %u still in all: a frame's comparisons %.2f ms (max %.2f), with the walks %.2f (max %.2f)\n", Lights::Effect(now).c_str(), now.still,
			check[check.size() / 2], check.back(), all[all.size() / 2], all.back());
		RewrittenResources::Forget();
	}
}

int main(int a_count, char**)
{
	Setup();
	if (a_count > 1) {
		Bench();
		BenchRooms();
		return 0;
	}
	NeverStill();
	Held();
	Order();
	ThereAndBack();
	Volumes();
	Rooms();
	Callers();
	Interruptions();
	SelfCheck();
	EveryField();
	LateWrites();
	WrittenWhileHidden();
	MixedThing();
	Sequences();
	Faults();
	LightsThatGo();
	if (g_failures)
		for (const auto& [what, count] : g_failed)
			std::printf("%d FAILED: %s\n", count, what.c_str());
	else
		std::printf("all passed\n");
	return g_failures ? 1 : 0;
}
