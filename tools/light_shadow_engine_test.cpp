// The files LightShadowCache is made of (LightShadowScene.h, LightShadowFlow.h, LightShadowRecord.h) on a game made of plain memory: objects
// laid out as in SkyrimSE.exe 1.5.97, their virtual functions, the engine's walk (Process1, OnVisible, 1412CA110), its choice of what casts
// (1412C7220) and its draws (141307160), and maps that are arrays. The engine side here is written from the disassembly, not from the files
// under test, and reads the memory itself.
//  1  every field that decides about the walk, the draw or the image, changed one at a time, for each kind of shape: the light's map in that
//     very frame, and the marks, are as if drawn from scratch
//  2  long random sequences with three lights, some of the changes made by "another thread" inside a frame
//  3  what can never be still is told apart, with the reason; a fade node that is not there any more is not touched
//  4  the self-check: passes; finds what nobody reports, a wrong copy, a wrong join; does not pass when nothing was drawn; is not held up by a
//     light that changes all the time; does not blame a change of another thread
//  5  the reasons for the game's way; kept maps of another size are made anew; one light at a time begins
// With any argument: how long the comparison takes.
// Build (x64 Native Tools prompt, in the repo): cl /std:c++20 /EHsc /O2 /W4 /WX /nologo /I src tools\light_shadow_engine_test.cpp && light_shadow_engine_test.exe
#define NOMINMAX
#include "Utils/LightShadowFlow.h"
#include "Utils/LightShadowScene.h"

#include <chrono>
#include <cstdio>
#include <map>
#include <random>
#include <set>

namespace
{
	using namespace LightShadow;

	int g_failures = 0;
	void Check(bool a_ok, const std::string& a_what)
	{
		if (!a_ok && ++g_failures <= 40)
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
	const Table g_node(kChildren, { 3 }), g_switch(kSwitch, { 3, 4 }), g_fade(kFade, { 3, 5 }), g_room(kRoom, { 3, 6 }), g_bsp(kBsp, { 3 }), g_billboard(kBillboardWalk, { 3 }),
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

	std::map<const void*, std::vector<const void*>> g_effects;  // a decal node's own list
	const void* g_unseen = nullptr;                              // a shape the engine leaves out for a reason nobody has read
	bool g_turned = false;                                       // which side of a BSP node the camera is on
	bool g_preprocess = false;                                   // the light's walk asks for the pre-processed answer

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
		std::map<const void*, std::vector<Memory*>> lists;  // the arrays behind the nodes' children

		explicit World(unsigned a_seed) :
			rng(a_seed) {}
		float F(float a, float b) { return std::uniform_real_distribution<float>(a, b)(rng); }
		int I(int a_count) { return static_cast<int>(rng() % static_cast<unsigned>(a_count)); }

		Memory* Object(const Table& a_table, std::size_t a_size, const char* a_name)
		{
			auto* object = heap.New(a_size);
			Put(object, 0x00, static_cast<const void*>(&a_table));
			Put(object, 0x10, a_name);
			Put(object, 0xF4, std::uint32_t{ 0x0A });
			return object;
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
			} else if (&a_table == &g_room) {
				auto* bound = heap.New(0x20);
				auto* box = heap.New(0x48);
				Put(box, 0x1C, I(2) ? -1.0f : 1.0f);
				Put(bound, 0x18, box);
				Put(node, 0x128, bound);
				Put(node, 0x130, I(2) ? 4 : 0);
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
			auto* mesh = heap.New(0x30);
			Put(mesh, 0x00, heap.NewBuffer());
			Put(mesh, 0x08, heap.NewBuffer());
			Put(shape, 0x138, mesh);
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
			return fade;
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
	};
	bool Reaches(const Light& a_light, const Sphere& a_bound)
	{
		const float p[3] = { a_bound.x - a_light.eye[0], a_bound.y - a_light.eye[1], a_bound.z - a_light.eye[2] };
		if (std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]) > a_light.radius + a_bound.r)
			return false;
		const float s = 0.70710678f;
		return a_light.kind || ((p[2] - p[0]) * s > -a_bound.r && (p[2] + p[0]) * s > -a_bound.r && (p[2] - p[1]) * s > -a_bound.r && (p[2] + p[1]) * s > -a_bound.r);
	}
	/// 1412C7220 for a light's map.
	bool Casts(const void* a_shape)
	{
		const void* property = Get<const void*>(a_shape, 0x128);
		if (Get<const void*>(property, 0) != &g_lighting)
			return false;
		const auto flags = Get<std::uint64_t>(property, 0x38);
		const void* alpha = Get<const void*>(a_shape, 0x120);
		const void* fade = Get<const void*>(property, 0x60);
		const void* effect = Get<const void*>(property, 0x68);
		if (Get<float>(fade, 0x130) * Get<float>(Get<const void*>(property, 0x78), 0x80) < 1.0f || flags & 0x8004)
			return false;
		if (alpha && Get<std::uint16_t>(alpha, 0x30) & 1)
			return false;
		return !(effect && Get<const void*>(effect, 0x20));
	}
	std::uint32_t LodTriangles(const void* a_shape, const void* a_fade)
	{
		const std::uint32_t lod = Get<std::uint8_t>(a_fade, 0x152) & 0x0F;
		const bool six = Get<std::uint8_t>(a_shape, 0x150) == 6;
		std::uint32_t sum = 0;
		for (std::uint32_t i = 0; i < lod && i < 4; ++i)
			sum += six ? Get<std::uint32_t>(a_shape, 0x1D8 + i * 8) : Get<std::uint32_t>(a_shape, 0x160 + i * 4);
		return sum;
	}

	/// The walk. a_record answers in front of every object, as in LightShadowCache.cpp's thunks.
	template <class Rec>
	void Walk(const void* a_object, const Light& a_light, Rec* a_record, const std::set<const void*>* a_leaveOut, std::vector<const void*>& o_shapes)
	{
		typename Rec::Step step;
		step.forward = true;
		if (a_record)
			step = a_record->Enter(a_object);
		const auto flags = Get<std::uint32_t>(a_object, 0xF4);
		bool visible = step.forward;
		if (visible && g_preprocess && flags & 1u << 12)
			visible = (flags & 1u << 20) != 0;
		else if (visible && !(flags & 1u << 11))
			visible = Reaches(a_light, Get<Sphere>(a_object, 0xE4));
		if (visible) {
			const auto kids = [&](auto&& a_each) {
				const auto* list = Get<const void* const*>(a_object, 0x118);
				for (int i = 0; i < Get<std::uint16_t>(a_object, 0x122); ++i)
					if (list[i])
						a_each(i, list[i]);
			};
			const auto go = [&](const void* a_kid) {
				if (!(Get<std::uint32_t>(a_kid, 0xF4) & 1))  // 140C57140
					Walk(a_kid, a_light, a_record, a_leaveOut, o_shapes);
			};
			const auto hand = [&] {
				if (!Get<const void*>(a_object, 0x128) || a_object == g_unseen || (a_leaveOut && a_leaveOut->contains(a_object)))
					return;
				o_shapes.push_back(a_object);
				if (a_record)
					a_record->Append(a_object);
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
			case kFade:
				if (Get<float>(a_object, 0x130) > 0.0f && Get<float>(a_object, 0x100) != 0.0f)
					kids([&](int, const void* a_kid) { go(a_kid); });
				break;
			case kBsp:
				if (g_turned) {
					std::vector<const void*> all;
					kids([&](int, const void* a_kid) { all.insert(all.begin(), a_kid); });
					for (const void* kid : all)
						go(kid);
					break;
				}
				[[fallthrough]];
			case kChildren:
			case kBillboardWalk:
			case kStrange:
				if (Get<std::uint8_t>(a_object, 0x150) && !Get<const void*>(a_object, 0x118)) {
					hand();
					break;
				}
				kids([&](int, const void* a_kid) { go(a_kid); });
				break;
			case kRoom:
				if (Get<std::uint32_t>(a_object, 0x130) != 4 || Get<float>(Get<const void*>(Get<const void*>(a_object, 0x128), 0x18), 0x1C) >= 0.0f)
					kids([&](int, const void* a_kid) { go(a_kid); });
				break;
			case kDecal:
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
				if (LodTriangles(a_object, Get<const void*>(property, 0x60)))
					hand();
				break;
			default:
				Check(false, "the walk knows every class");
			}
		}
		if (a_record)
			a_record->Leave(step);
	}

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
		mix(Get<std::uint64_t>(property, 0x38));
		if (const void* alpha = Get<const void*>(a_shape, 0x120); alpha && Get<std::uint16_t>(alpha, 0x30) & 0x200) {
			const void* const material = Get<const void*>(property, 0x78);
			mix(Get<std::uint8_t>(alpha, 0x32));
			mix(Get<std::array<float, 8>>(material, 0x0C)), mix(Get<int>(material, 0x70));
			auto* const texture = Get<Texture*>(Get<const void*>(Get<const void*>(material, 0x48), 0x48), 0x00);
			mix(texture), mix(texture->version);
		}
		if (Get<std::uint32_t>(a_shape, 0xF4) & 1u << 27)
			mix(static_cast<std::uint8_t>(Get<std::uint8_t>(fade, 0x152) & 0x0F));
		switch (Get<std::uint8_t>(a_shape, 0x150)) {
		case 5:
		case 6:
			mix(LodTriangles(a_shape, fade));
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
		const auto position = Get<std::array<float, 3>>(a_shape, 0xA0);
		const float reach = Get<Sphere>(a_shape, 0xE4).r;
		for (int i = 0; i < 40; ++i) {
			const auto next = [&seed] { return static_cast<float>((seed = seed * 6364136223846793005ull + 1442695040888963407ull) >> 40) / 16777216.0f * 2.0f - 1.0f; };
			const float w[3] = { position[0] + next() * reach * 0.57f - a_view.eye[0], position[1] + next() * reach * 0.57f - a_view.eye[1], position[2] + next() * reach * 0.57f - a_view.eye[2] };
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
		bool noJoin = false, noDraws = false, noProbes = false;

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

	struct Game
	{
		World& world;
		Lights flow;
		std::vector<Light> lights;
		double now = 1.0;
		int place = 0;
		std::uint64_t rooms = 0;
		std::function<void()> beforeWalk, beforeDraws;
		std::vector<std::string> errors;
		std::vector<Image> images;
		std::vector<double> prepared;  // ms, each light and frame

		explicit Game(World& a_world) :
			world(a_world)
		{
			flow.log = [this](bool a_error, const std::string& a_text) {
				if (a_error)
					errors.push_back(a_text);
			};
		}
		static void Mark(const std::vector<const void*>& a_shapes, std::uint32_t a_bit)
		{
			for (const void* shape : a_shapes) {
				auto* lit = Get<Memory*>(Get<const void*>(shape, 0x128), 0x70);
				Put(lit, 0x1C, Get<std::uint32_t>(lit, 0x1C) | a_bit);
			}
		}
		/// One light's map from nothing, and the shapes it lights.
		Image FromScratch(const Light& a_light, std::vector<const void*>& o_shapes)
		{
			Image image = SoftGpu::Blank();
			Walk<Lights::Rec>(world.root, a_light, nullptr, nullptr, o_shapes);
			const Map map = MakeMap(a_light);
			for (std::uint32_t v = 0; v < map.count; ++v)
				for (const void* shape : o_shapes)
					if (Casts(shape))
						DrawShape(shape, map.views[v], a_light.radius, image);
			return image;
		}
		void Frame()
		{
			flow.BeginFrame(now += 0.02, &place + place, RewrittenResources::NextFrame());
			for (const auto& light : lights)
				flow.See(light.id);
			for (auto* shape : world.shapes)
				Put(Get<Memory*>(Get<const void*>(shape, 0x128), 0x70), 0x1C, std::uint32_t{ 0 });
			images.assign(lights.size(), {});
			std::vector<std::vector<const void*>> handed(lights.size());
			for (std::size_t i = 0; i < lights.size(); ++i) {
				const auto& light = lights[i];
				Lights::Request request;
				std::memset(&request.key, 0, sizeof(request.key));
				std::copy_n(light.eye, 3, request.key.eye);
				request.key.radius = light.radius, request.key.kind = light.kind, request.key.rooms = rooms;
				request.root = world.root;
				request.mark = 1u << light.number;
				request.preprocess = g_preprocess;
				auto& entry = *flow.Current(light.id);
				RewrittenResources::Take();
				const auto start = std::chrono::steady_clock::now();
				const auto walk = flow.Prepare(light.id, entry, request);
				prepared.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
				if (beforeWalk)
					beforeWalk();
				auto& shapes = handed[i];
				if (walk == Lights::Walk::kPlain) {
					Walk<Lights::Rec>(world.root, light, nullptr, nullptr, shapes);
				} else {
					Walk(world.root, light, &entry.cache.record, nullptr, shapes);
					if (!flow.AfterWalk(light.id, entry)) {
						const std::set<const void*> first(shapes.begin(), shapes.end());
						Walk<Lights::Rec>(world.root, light, nullptr, &first, shapes);
					}
				}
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
				auto& entry = *flow.Current(light.id);
				const std::uint32_t slice = static_cast<std::uint32_t>((i + flow.Frame() / 7) % 4);  // the engine gives them out anew
				flow.gpu.slices[slice] = SoftGpu::Blank();
				const Map map = MakeMap(light);
				const bool kept = flow.UsesKeptMap(entry);
				for (std::uint32_t v = 0; v < map.count; ++v) {
					if (kept)
						flow.BeginMap(light.id, entry, v, map.count, slice);
					for (std::size_t s = 0; s < handed[i].size(); ++s) {
						if (!casts[i][s])
							continue;
						if (kept && flow.Sorting() && !flow.gpu.noDraws) {
							flow.SortPass(handed[i][s]);
							flow.BindTarget();
						}
						const bool probe = flow.gpu.target && flow.gpu.target != entry.kept.get();
						if (!(probe && flow.gpu.noProbes))
							DrawShape(handed[i][s], map.views[v], light.radius, flow.gpu.target ? const_cast<SoftGpu::Map*>(flow.gpu.target)->image : flow.gpu.slices[slice]);
					}
					if (kept)
						flow.EndMap(map.views[v], true);
				}
				images[i] = flow.gpu.slices[slice];
			}
		}
		void CheckFrame(const std::string& a_what)
		{
			Frame();
			std::map<const void*, std::uint32_t> marks;
			for (auto* shape : world.shapes)
				marks[shape] = Get<std::uint32_t>(Get<const void*>(Get<const void*>(shape, 0x128), 0x70), 0x1C);
			std::map<const void*, std::uint32_t> wanted;
			for (std::size_t i = 0; i < lights.size(); ++i) {
				std::vector<const void*> shapes;
				Check(FromScratch(lights[i], shapes) == images[i], a_what + ": the map of light " + std::to_string(i));
				for (const void* shape : shapes)
					wanted[shape] |= 1u << lights[i].number;
			}
			for (const auto& [shape, bits] : marks)
				Check(bits == wanted[shape], a_what + ": the marks");
		}
	};

	Light MakeLight(int a_index, int a_kind) { return { reinterpret_cast<const void*>(static_cast<std::uintptr_t>(0x10000 + a_index * 0x100)), { a_index * 7.0f, 0.0f, -10.0f }, 130.0f, a_kind, static_cast<std::uint32_t>(a_index + 1) }; }

	void Setup()
	{
		auto& classes = EngineScene::classes;
		classes.nodeWalks = { kChildren, kSwitch, kFade, kRoom, kBsp };
		classes.billboardWalk = kBillboardWalk;
		classes.shapeWalk = kShapeWalk;
		classes.segmentsWalk = kSegments;
		classes.meshLodWalk = kMeshLod;
		classes.lodPartsWalk = kLodParts;
		classes.lightingRtti = g_rttiLighting;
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
			{ "mesh", [=](World& w, Memory* s) { auto* m = w.heap.New(0x30); Put(m, 0, w.heap.NewBuffer()), Put(m, 8, w.heap.NewBuffer()); Put(s, 0x138, m); return true; } },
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
			{ "fade node hidden", [=](World&, Memory* s) { flip(fade(s), 0xF4, 1); return true; } },
			{ "node always drawn", [=](World&, Memory* s) { flip(fade(s), 0xF4, 1u << 11); return true; } },
			{ "detached", [=](World& w, Memory* s) { w.Detach(fade(s)); w.Bounds(w.root); return true; } },
			{ "shape detached", [=](World& w, Memory* s) { w.Detach(s); w.Bounds(w.root); return true; } },
			{ "attached elsewhere", [=](World& w, Memory* s) { auto* f = fade(s); w.Detach(f); w.Attach(w.homes[1], f); w.Bounds(w.root); return true; } },
			{ "something new", [=](World& w, Memory*) { w.Attach(w.homes[2], w.Thing()); w.Bounds(w.root); return true; } },
			{ "switched off", [=](World&, Memory* s) { if (!isA(parent(s), g_switch)) return false; Put(parent(s), 0x12C, -1); return true; } },
			{ "switched to another", [=](World& w, Memory* s) { if (!isA(parent(s), g_switch)) return false; w.Attach(parent(s), w.Shape(3, 0, 0, 40, fade(s))); w.Bounds(w.root); Put(parent(s), 0x12C, 1); return true; } },
			{ "switch's child out of date", [=](World&, Memory* s) { if (!isA(parent(s), g_switch)) return false; Put(parent(s), 0x134, Get<int>(parent(s), 0x134) + 1); return true; } },
			{ "room's mode", [=](World&, Memory* s) { if (!isA(parent(s), g_room)) return false; Put(parent(s), 0x130, Get<int>(parent(s), 0x130) ^ 4); return true; } },
			{ "room's box", [=](World&, Memory* s) { if (!isA(parent(s), g_room)) return false; Put(parent(s), 0x130, 4); add(Get<Memory*>(Get<Memory*>(parent(s), 0x128), 0x18), 0x1C, -5.0f); return true; } },
			{ "room's box, the mode having been set", [=](World&, Memory* s) { auto* room = parent(s); if (!isA(room, g_room) || Get<int>(room, 0x130) != 4) return false; add(Get<Memory*>(Get<Memory*>(room, 0x128), 0x18), 0x1C, -5.0f); return true; } },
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
					for (unsigned seed = 0; seed < 5; ++seed) {
						World world(seed * 31 + type);
						world.Build(25, type);
						g_preprocess = kind == 0 && seed % 2 == 0;
						Game game(world);
						game.lights = { MakeLight(0, kind) };
						for (int i = 0; i < 60; ++i)
							game.CheckFrame("1 before " + std::string(change.name));
						Check(game.flow.UsesKeptMap(*game.flow.Find(game.lights[0].id)), "1 the light has a kept map");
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
			auto* buffer = Get<Buffer*>(Get<void*>(world.AnyShape(), 0x138), 0);
			auto* const late = buffer;
			const auto write = [&] {
				if (std::exchange(buffer, nullptr))
					++late->version, RewrittenResources::Note(late);
			};
			(seed % 2 ? game.beforeDraws : game.beforeWalk) = write;  // after all lights were compared, or after the first
			const auto parts = game.flow.total.parts;
			game.Frame();
			game.beforeDraws = game.beforeWalk = nullptr;
			for (int i = 0; i < 60; ++i)
				game.CheckFrame("1 the frame after a late write, and on");
			seen += game.flow.total.parts != parts;
			RewrittenResources::Forget();
		}
		Check(seen > 15, "1 late writes that show");
	}

	// ---- 2. random sequences ------------------------------------------------------------------------------------------------------------------

	void Sequences()
	{
		const auto changes = Changes();
		int kept = 0, frames = 0, races = 0;
		std::uint32_t rounds = 0, parts = 0, whole = 0;
		for (unsigned seed = 0; seed < 14; ++seed) {
			World world(seed + 900);
			world.Build(60);
			g_preprocess = false;
			Game game(world);
			game.lights = { MakeLight(0, 0), MakeLight(1, 2), MakeLight(2, 0) };
			game.now = 100.0;
			for (int i = 0; i < 1400; ++i) {
				g_turned = world.I(2) == 0;
				if (world.I(seed % 3 ? 40 : 6) == 0)
					for (int tries = 0; tries < 5; ++tries)
						if (const auto& change = changes[static_cast<std::size_t>(world.I(static_cast<int>(changes.size()) - 9))]; std::string_view(change.name) != "another property" && change.make(world, world.AnyShape()))
							break;
				if (world.I(500) == 0)
					game.lights[1].eye[0] += 3.0f;
				if (world.I(5) == 0) {
					++races;
					const auto race = [&] {
						auto* s = world.AnyShape();
						auto* f = Get<Memory*>(Get<const void*>(s, 0x128), 0x60);
						switch (world.I(3)) {
						case 0: Put(f, 0x130, Get<float>(f, 0x130) < 1.0f ? 1.0f : 0.4f); break;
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
			RewrittenResources::Forget();
		}
		g_turned = false;
		Check(kept > frames * 3 / 4 && rounds > 10, "2 the lights had their kept maps");
		Check(parts > whole * 2, "2 most changes are drawn again in part");
		std::printf("2 %d light-frames, %d with a kept map, %d frames with a change by another thread, %u self-check rounds passed\n", frames, kept, races, rounds);
	}

	// ---- 3. what is never still -------------------------------------------------------------------------------------------------------------------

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
		scene.Signature(fade);
		Put(fade, 0xF4, Get<std::uint32_t>(fade, 0xF4) | 1);
		scene.Signature(fade);
		scene.Signature(world.homes[1]);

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
		Check(EngineScene::Reach({ 1, 2, 3, 10 }).r == 27.0f && EngineScene::Reach({ 1, 2, 3, 0 }).r > 1e29f, "3 reach");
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
		Lights::Light& Of(int a_light) { return *game.flow.Find(game.lights[static_cast<std::size_t>(a_light)].id); }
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
			auto* shape = a_scene.Casting(0);
			a_scene.game.FromScratch(a_light, seen);
			if (std::find(seen.begin(), seen.end(), shape) == seen.end())
				return shape;
		}
	}

	void SelfCheck()
	{
		const std::vector<Light> three = { MakeLight(0, 0), MakeLight(1, 2), MakeLight(2, 0) };
		{
			Scene s(1, three);
			s.Run(9000);  // three minutes: a round every half minute
			Check(s.Total().rounds >= 5 && s.game.flow.Look().checked == 3 && s.game.errors.empty(), "4 every light is checked");
			Check(s.Total().empty == 0 && s.Total().probeDraws > 0, "4 with draws");
		}
		{
			Scene s(2, { MakeLight(0, 0), Corner() });
			s.Run(4000);
			const auto rounds = s.Of(1).rounds;
			++Get<Buffer*>(Get<void*>(OutsideOf(s, Corner()), 0x138), 0)->version;  // nobody says so
			s.Run(9000);
			Check(s.Total().differences == 1 && !s.game.errors.empty() && s.game.errors[0].find("texels of its kept map differ") != std::string::npos, "4 an unreported rewrite is found");
			Check(s.game.errors.size() > 1 && s.game.errors[1].find("reference") != std::string::npos, "4 and the objects named");
			Check(s.Of(0).why == Reason::kFailedCheck && !s.game.flow.UsesKeptMap(s.Of(0)), "4 the light is drawn the game's way");
			Check(s.Of(1).rounds > rounds + 3, "4 the other one goes on");
			s.game.CheckFrame("4 after a failed check");
			s.game.place = 1;
			s.Run(100);
			Check(s.game.flow.UsesKeptMap(s.Of(0)), "4 another chance in another place");
		}
		{
			Scene s(3, { MakeLight(0, 0) });
			s.game.flow.gpu.copyOffset = 1;
			s.Run(400);
			Check(s.Total().differences == 1 && s.Total().rounds == 0 && s.game.errors[0].find("kept map it was copied from") != std::string::npos, "4 a copy into the wrong slice is found");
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
			Check(s.Total().differences == 1 && s.game.errors[0].find("lack what its kept map holds") != std::string::npos, "4 a join that does not happen is found");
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
			Check(s.Total().rounds == 0 && s.Total().empty >= 1, "4 two empty maps are no passed check");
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
			Check(s.Of(1).rounds >= 2 && s.Of(2).rounds >= 2 && s.Of(0).rounds <= 1, "4 a light that never rests does not hold up the others");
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
			Check(s.Total().disturbed >= 3 && s.Of(0).rounds <= 1 && s.Of(1).rounds >= 3 && s.game.flow.UsesKeptMap(s.Of(0)),
				"4 rounds are given up, and the other light gets its own: " + std::to_string(s.Total().disturbed) + ", " + std::to_string(s.Of(0).rounds) + ", " + std::to_string(s.Of(1).rounds));
		}
		{
			int wrong = 0;
			std::uint32_t given = 0, passed = 0;
			for (unsigned seed = 0; seed < 20; ++seed) {
				Scene s(seed + 40, { MakeLight(0, 0) });
				while (!s.Total().keptFrames)
					s.Run(1);
				for (int i = 0; i < 600; ++i) {  // whatever is drawn again fades at that moment, and only then
					if (i < 400) {
						s.game.beforeWalk = [&] {
							for (auto* node : s.world.nodes)
								if (Get<const void*>(node, 0) == &g_fade)
									Put(node, seed % 2 ? 0x130 : 0x100, seed % 2 ? 0.3f : 0.0f);
						};
						s.game.Frame();
						s.game.beforeWalk = nullptr;
						for (auto* node : s.world.nodes)
							if (Get<const void*>(node, 0) == &g_fade)
								Put(node, seed % 2 ? 0x130 : 0x100, 1.0f);
					}
					s.game.CheckFrame("4 after a race");
				}
				wrong += static_cast<int>(s.game.errors.size());
				given += s.Total().disturbed, passed += s.Total().rounds;
			}
			Check(wrong == 0 && given > 0 && passed > 0, "4 a change by another thread is no failure");
		}
		{
			Scene s(61, { MakeLight(0, 0) });
			while (!s.Total().keptFrames)
				s.Run(1);
			g_unseen = s.Casting(0);
			s.Run(60);
			Check(s.game.errors.empty(), "4 once is no failure");
			s.Run(500);
			Check(s.Total().differences == 1 && s.game.errors[0].find("no longer draws objects of its kept map") != std::string::npos && s.game.errors[1].find("'shape'") != std::string::npos,
				"4 an object the game leaves out for an unknown reason is found, and named");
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
			for (const Reason why : { Reason::kOff, Reason::kNotInstalled, Reason::kObjectList, Reason::kOtherScene, Reason::kUnreadable }) {
				s.game.flow.BeginFrame(s.game.now += 0.02, &s, false);
				s.game.flow.Refuse(&s.game.flow.See(s.game.lights[0].id), why);
				Check(entry.why == why && !s.game.flow.UsesKeptMap(entry) && entry.cache.Now() == Lights::Cache::State::kPlain, "5 refused");
				s.game.Frame();
				Check(entry.why == why || why != Reason::kOff, "5 and for a while after it");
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
			request.root = s.world.root;
			s.game.flow.BeginFrame(s.game.now += 0.02, &s, false);
			auto& seen = s.game.flow.See(light.id);
			std::vector<const void*> shapes;
			Check(s.game.flow.Prepare(light.id, seen, request) == Lights::Walk::kRecorded, "5 walked");
			Walk(static_cast<const void*>(s.world.root), light, &seen.cache.record, nullptr, shapes);
			Check(s.game.flow.AfterWalk(light.id, seen), "5 agreed");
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
			auto* buffer = Get<Buffer*>(Get<void*>(s.Casting(0), 0x138), 0);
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
			Check(s.Total().keptFrames > 950 && s.game.flow.Look().unkept[EngineScene::kOwnWalk] == 1, "5 decals do not take the kept map away");
			g_effects.clear();
		}
		std::printf("5 reasons, maps and turns\n");
	}
}

/// How long the comparison takes in a frame in which nothing changes.
void Bench()
{
	for (const int things : { 1500, 6000 }) {
		World world(1);
		world.Build(things);
		Game game(world);
		game.lights = { MakeLight(0, 2) };
		for (int i = 0; i < 100; ++i)
			game.Frame();
		game.prepared.clear();
		for (int i = 0; i < 300; ++i)
			game.Frame();
		std::sort(game.prepared.begin(), game.prepared.end());
		const auto counts = game.flow.Look();
		std::printf("%u still shapes, %u nodes: the comparison takes %.3f ms (median), %.3f ms (95 of 100)\n", counts.still, counts.nodes, game.prepared[150], game.prepared[285]);
	}
}

int main(int a_count, char**)
{
	Setup();
	if (a_count > 1) {
		Bench();
		return 0;
	}
	NeverStill();
	Order();
	SelfCheck();
	EveryField();
	LateWrites();
	Sequences();
	if (g_failures)
		std::printf("%d FAILED\n", g_failures);
	else
		std::printf("all passed\n");
	return g_failures ? 1 : 0;
}
