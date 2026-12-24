// src/Utils/LightShadowRecord.h against real scenes: the shapes, meshes, world bounds and shadow lights of fidelity captures (read only).
//  1  every vertex of a shape lies inside the space the record takes it to fill (EngineScene::Place of the sphere around its vertices)
//  2  for each shadow light of the capture: shapes leave its map a few at a time; clearing their footprints and drawing again what touches them
//     gives the map drawn from scratch, texel for texel. Omni and hemisphere lights as the game projects them; spot lights with a cone of 90
//     degrees. A capture does not hold the lights' directions: each light is tried in several.
//  3  the same shapes in a cell with rooms, below a list as the engine makes it (LightCache and Record, frame by frame): the shapes sorted into
//     twelve rooms by place, what the capture says hangs below a node that rooms share into such nodes, listed for each room (a capture does not
//     hold the rooms themselves). Rooms come and go, shapes move, leave, and go from one room to another: each frame's map is the one drawn
//     from scratch, and the kept map is in use.
// Build (x64 Native Tools prompt, in the repo): cl /std:c++20 /EHsc /O2 /W4 /WX /nologo /I src /external:I <nlohmann include> /external:W0
//   tools\light_shadow_capture_test.cpp && light_shadow_capture_test.exe <capture folders>
#define NOMINMAX
#include "Utils/LightShadowScene.h"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <string>

namespace
{
	using namespace LightShadow;
	using Json = nlohmann::json;

	int g_failures = 0;
	constexpr int kSize = 512;

	struct Mesh
	{
		std::vector<float> positions;
		std::vector<std::uint16_t> indices;
	};
	struct Shape
	{
		const Mesh* mesh;
		Sphere bound, space;
		float rotate[9], translate[3], scale;
		std::string name;
		bool shared;  ///< below a node that rooms share

		void World(const float* a_local, float (&o_world)[3]) const
		{
			for (int r = 0; r < 3; ++r)
				o_world[r] = (rotate[r * 3] * a_local[0] + rotate[r * 3 + 1] * a_local[1] + rotate[r * 3 + 2] * a_local[2]) * scale + translate[r];
		}
	};
	struct Fragment
	{
		std::uint32_t texel;
		std::uint16_t depth;
	};

	struct Point
	{
		float x, y, z, w;
	};

	/// Fills a triangle at the texel centres (the same code for every map, so only what is drawn where matters).
	void Fill(const Point (&a_corner)[3], const View& a_view, std::vector<Fragment>& io_fragments)
	{
		float px[3], py[3], pz[3];
		for (int i = 0; i < 3; ++i) {
			px[i] = a_view.viewport[0] + (a_corner[i].x / a_corner[i].w * 0.5f + 0.5f) * a_view.viewport[2];
			py[i] = a_view.viewport[1] + (0.5f - a_corner[i].y / a_corner[i].w * 0.5f) * a_view.viewport[3];
			pz[i] = a_corner[i].z / a_corner[i].w;
		}
		const double area = (static_cast<double>(px[1]) - px[0]) * (static_cast<double>(py[2]) - py[0]) - (static_cast<double>(px[2]) - px[0]) * (static_cast<double>(py[1]) - py[0]);
		if (area == 0.0 || !std::isfinite(area))
			return;
		const auto [minX, maxX] = std::minmax({ px[0], px[1], px[2] });
		const auto [minY, maxY] = std::minmax({ py[0], py[1], py[2] });
		const auto clampTo = [](float v, float low, float high) { return static_cast<int>(std::clamp(v, low, high)); };
		const int x0 = clampTo(std::floor(minX), a_view.viewport[0], a_view.viewport[0] + a_view.viewport[2]), x1 = clampTo(std::ceil(maxX), a_view.viewport[0], a_view.viewport[0] + a_view.viewport[2]);
		const int y0 = clampTo(std::floor(minY), a_view.viewport[1], a_view.viewport[1] + a_view.viewport[3]), y1 = clampTo(std::ceil(maxY), a_view.viewport[1], a_view.viewport[1] + a_view.viewport[3]);
		for (int y = y0; y < y1; ++y)
			for (int x = x0; x < x1; ++x) {
				const double cx = x + 0.5, cy = y + 0.5;
				const double b0 = ((px[1] - cx) * (py[2] - cy) - (px[2] - cx) * (py[1] - cy)) / area, b1 = ((px[2] - cx) * (py[0] - cy) - (px[0] - cx) * (py[2] - cy)) / area;
				const double b2 = 1.0 - b0 - b1;
				if (b0 < 0.0 || b1 < 0.0 || b2 < 0.0)
					continue;
				const double depth = b0 * pz[0] + b1 * pz[1] + b2 * pz[2];
				if (depth >= 0.0 && depth <= 1.0)
					io_fragments.push_back({ static_cast<std::uint32_t>(y * kSize + x), static_cast<std::uint16_t>(depth * 65535.0) });
			}
	}

	std::vector<Fragment> Draw(const Shape& a_shape, const Map& a_map, float a_radius)
	{
		std::vector<Fragment> fragments;
		std::vector<Point> points(a_shape.mesh->positions.size() / 3);
		for (std::uint32_t v = 0; v < a_map.count; ++v) {
			const auto& view = a_map.views[v];
			for (std::size_t i = 0; i < points.size(); ++i) {
				float world[3];
				a_shape.World(&a_shape.mesh->positions[i * 3], world);
				for (int k = 0; k < 3; ++k)
					world[k] -= view.eye[k];
				const auto& m = view.matrix;
				const float p[3] = { m[0][0] * world[0] + m[0][1] * world[1] + m[0][2] * world[2], m[1][0] * world[0] + m[1][1] * world[1] + m[1][2] * world[2],
					m[2][0] * world[0] + m[2][1] * world[1] + m[2][2] * world[2] };
				const float length = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
				if (view.kind == View::Kind::kPerspective) {
					points[i] = { p[0], p[1], p[2] * (length / a_radius) / std::max(length, 1e-6f), p[2] };
				} else {  // Utility.hlsl, RENDER_SHADOWMAP_PB: the reflection of the direction, over its z
					const float s = p[2] / std::max(length, 1e-6f) + view.side;
					points[i] = { p[0] / std::max(length, 1e-6f) / s, p[1] / std::max(length, 1e-6f) / s, view.side * p[2] < -0.3f * length ? 2.0f : length / a_radius, 1.0f };
				}
			}
			const auto& indices = a_shape.mesh->indices;
			for (std::size_t t = 0; t + 2 < indices.size(); t += 3) {
				if (indices[t] >= points.size() || indices[t + 1] >= points.size() || indices[t + 2] >= points.size())
					continue;
				const Point corner[3] = { points[indices[t]], points[indices[t + 1]], points[indices[t + 2]] };
				if (view.kind == View::Kind::kParaboloid) {
					if (corner[0].z <= 1.0f && corner[1].z <= 1.0f && corner[2].z <= 1.0f)
						Fill(corner, view, fragments);
					continue;
				}
				// Cut at a near plane.
				constexpr float kNear = 1.0f;
				Point polygon[4];
				int count = 0;
				for (int i = 0; i < 3; ++i) {
					const Point &a = corner[i], &b = corner[(i + 1) % 3];
					if (a.w >= kNear)
						polygon[count++] = a;
					if ((a.w >= kNear) != (b.w >= kNear)) {
						const float s = (kNear - a.w) / (b.w - a.w);
						polygon[count++] = { a.x + (b.x - a.x) * s, a.y + (b.y - a.y) * s, a.z + (b.z - a.z) * s, kNear };
					}
				}
				for (int i = 2; i < count; ++i)
					Fill({ polygon[0], polygon[i - 1], polygon[i] }, view, fragments);
			}
		}
		std::sort(fragments.begin(), fragments.end(), [](const Fragment& a, const Fragment& b) { return a.texel < b.texel || (a.texel == b.texel && a.depth < b.depth); });
		fragments.erase(std::unique(fragments.begin(), fragments.end(), [](const Fragment& a, const Fragment& b) { return a.texel == b.texel; }), fragments.end());
		return fragments;
	}

	struct Light
	{
		std::string kind;
		float eye[3];
		float radius;
	};
	/// Direction a_way: the cone or the first hemisphere looks along it.
	Map MakeMap(const Light& a_light, const float (&a_way)[3])
	{
		Map map;
		std::memset(&map, 0, sizeof(map));
		map.width = map.height = kSize;
		map.count = a_light.kind == "shadow-omni" ? 2 : 1;
		const float up[3] = { std::abs(a_way[2]) > 0.9f ? 1.0f : 0.0f, 0.0f, std::abs(a_way[2]) > 0.9f ? 0.0f : 1.0f };
		float x[3] = { up[1] * a_way[2] - up[2] * a_way[1], up[2] * a_way[0] - up[0] * a_way[2], up[0] * a_way[1] - up[1] * a_way[0] };
		const float length = std::sqrt(x[0] * x[0] + x[1] * x[1] + x[2] * x[2]);
		for (float& c : x)
			c /= length;
		const float y[3] = { a_way[1] * x[2] - a_way[2] * x[1], a_way[2] * x[0] - a_way[0] * x[2], a_way[0] * x[1] - a_way[1] * x[0] };
		for (std::uint32_t i = 0; i < map.count; ++i) {
			auto& v = map.views[i];
			v.kind = a_light.kind == "shadow-spot" ? View::Kind::kPerspective : View::Kind::kParaboloid;
			v.side = i ? -1.0f : 1.0f;
			std::copy_n(a_light.eye, 3, v.eye);
			std::copy_n(x, 3, v.matrix[0]);
			std::copy_n(y, 3, v.matrix[1]);
			std::copy_n(a_way, 3, v.matrix[2]);
			if (v.kind == View::Kind::kPerspective)
				std::copy_n(a_way, 3, v.matrix[3]);
			else
				v.matrix[3][3] = 1.0f;
			v.viewport[1] = i ? kSize / 2.0f : 0.0f;
			v.viewport[2] = kSize;
			v.viewport[3] = map.count == 2 ? kSize / 2.0f : kSize;
		}
		return map;
	}

	// ---- 3. a cell with rooms -----------------------------------------------------------------------------------------------------------------

	struct Object
	{
		const Shape* shape = nullptr;  // none: a node
		std::size_t image = 0;
		int moved = 0;                 // how often: the record sees that, and the image is another one
		std::vector<const Object*> kids;
		Object* parent = nullptr;
	};
	/// The scene as Record asks for it. What of a shape's memory decides is part of light_shadow_engine_test.cpp.
	struct Cell
	{
		using Object = const ::Object*;
		struct NodeState
		{};
		struct ShapeState
		{
			int moved = 0;
			Sphere space;
		};
		static bool IsShape(Object a) { return a->shape != nullptr; }
		static bool Hidden(Object) { return false; }
		static std::uint8_t Unkept(Object) { return kMayBeStill; }
		static std::uint8_t Unkept(Object, bool) { return kMayBeStill; }
		static std::span<const Object> Kids(Object a) { return a->kids; }
		static Object Parent(Object a) { return a->parent; }
		static Sphere BoundOf(Object) { return {}; }
		static Sphere Space(const ShapeState& s) { return s.space; }
		static Sphere SpaceNow(Object a) { return a->shape->space; }
		static std::uint32_t SpaceVersion(const ShapeState&) { return 0; }
		static bool Measured(const ShapeState&) { return true; }
		static bool Measure(Object, const ShapeState&) { return true; }
		static bool ByPlace(const NodeState&) { return false; }
		static void ReadClass(Object, NodeState&) {}
		static void ReadClass(Object, ShapeState&) {}
		static bool SameClass(Object a, const NodeState&) { return !a->shape; }
		static bool SameClass(Object a, const ShapeState&) { return a->shape; }
		static void Read(Object, NodeState&, bool) {}
		static void Read(Object a, ShapeState& o, bool) { o = { a->moved, a->shape->space }; }
		static bool Same(Object a, const NodeState&) { return !a->shape; }
		static bool Same(Object a, const ShapeState& s) { return a->shape && a->moved == s.moved; }
		static std::string Difference(Object, const ShapeState&) { return {}; }
		static void Mark(Object, std::uint32_t) {}
		static void PrefetchNew(Object) {}
		static void PrefetchNode(Object) {}
		static void PrefetchShape(Object, const ShapeState&) {}
	};
	struct RoomKey
	{
		std::uint64_t rooms;
	};

	void Rooms(const std::vector<const Shape*>& a_lit, const std::vector<std::vector<Fragment>>& a_images, const Map& a_map, std::mt19937& a_rng, std::int64_t (&io_counts)[6])
	{
		constexpr std::size_t kRooms = 12;
		std::vector<std::unique_ptr<Object>> objects;
		const auto fresh = [&objects] { return objects.emplace_back(std::make_unique<Object>()).get(); };
		std::vector<Object*> rooms, shared, shapes;
		for (std::size_t i = 0; i < kRooms; ++i)
			rooms.push_back(fresh()), shared.push_back(fresh());  // shared[i]: of the rooms i and i + 1
		const auto attach = [](Object* a_node, Object* a_kid) { a_node->kids.push_back(a_kid), a_kid->parent = a_node; };
		const auto detach = [](Object* a_kid) { std::erase(a_kid->parent->kids, a_kid), a_kid->parent = nullptr; };
		float low[2] = { 1e9f, 1e9f }, high[2] = { -1e9f, -1e9f };
		for (const auto* shape : a_lit)
			for (int k = 0; k < 2; ++k)
				low[k] = std::min(low[k], shape->space.r < 1e6f ? (&shape->space.x)[k] : low[k]), high[k] = std::max(high[k], shape->space.r < 1e6f ? (&shape->space.x)[k] : high[k]);
		for (std::size_t i = 0; i < a_lit.size(); ++i) {
			auto* object = fresh();
			object->shape = a_lit[i], object->image = i;
			const auto place = [&](int k, int a_count) { return std::clamp(static_cast<int>(((&a_lit[i]->space.x)[k] - low[k]) / std::max(high[k] - low[k], 1.0f) * static_cast<float>(a_count)), 0, a_count - 1); };
			const auto room = static_cast<std::size_t>(place(0, 4) * 3 + place(1, 3));
			attach(a_lit[i]->shared ? shared[room] : rooms[room], object);
			shapes.push_back(object);
		}
		std::vector<char> seen(kRooms, 1);
		using Cache = LightCache<Cell, RoomKey>;
		Cache cache;
		std::vector<std::uint16_t> kept(kSize * kSize, 0xFFFF);
		std::vector<const Object*> list, handed;
		Roots<const Object*> roots;
		const std::function<void(const Object*, bool)> walk = [&](const Object* a_object, bool a_recorded) {
			typename Cache::Rec::Step step;
			if (a_recorded)
				step = cache.record.Enter(a_object);
			if (step.forward && a_object->shape && (!a_recorded || cache.record.Append(a_object)))
				handed.push_back(a_object);
			if (step.forward)
				for (const auto* kid : a_object->kids)
					walk(kid, a_recorded);
			if (a_recorded)
				cache.record.Leave(step);
		};
		const auto put = [&a_images](std::vector<std::uint16_t>& io_map, const Object* a_shape) {
			for (const auto& f : a_images[a_shape->image])
				io_map[f.texel] = std::min(io_map[f.texel], static_cast<std::uint16_t>(std::max<int>(f.depth - a_shape->moved % 7, 0)));
		};
		const auto any = [&a_rng](std::size_t a_count) { return static_cast<std::size_t>(a_rng() % a_count); };
		for (std::uint32_t frame = 1; frame <= 260; ++frame) {
			if (frame > 60 && frame % 4 == 0) {
				if (any(3) == 0)
					seen[any(kRooms)] ^= 1;
				for (std::size_t n = any(3); n > 0; --n) {
					auto* shape = shapes[any(shapes.size())];
					switch (any(3)) {
					case 0: ++shape->moved; break;
					case 1: if (shape->parent) detach(shape); break;
					default:
						if (shape->parent)
							detach(shape);
						attach(any(2) ? rooms[any(kRooms)] : shared[any(kRooms)], shape);
						break;
					}
				}
			}
			list.clear();
			for (std::size_t i = 0; i < kRooms; ++i)
				if (seen[i]) {
					list.push_back(rooms[i]);
					if (i)
						list.push_back(shared[i - 1]);
					list.push_back(shared[i]);
				}
			RootsOf<const Object*>(list, nullptr, [](const Object*) { return false; }, roots);
			io_counts[0] += roots.again;
			const auto& plan = cache.Begin(RoomKey{ 1 }, roots, frame, frame * 0.02, 1, true);
			handed.clear();
			const bool recorded = plan.walk != Cache::Walk::kPlain;
			for (const auto* start : list)
				walk(start, recorded);
			if (recorded && cache.AfterWalk() != Cache::Next::kDone) {
				for (const auto* start : list)
					walk(start, true);
				cache.AfterSecondWalk();
				std::sort(handed.begin(), handed.end());
				handed.erase(std::unique(handed.begin(), handed.end()), handed.end());
			}
			cache.SetMap(a_map);
			if (plan.kept) {
				if (plan.paintAll)
					std::fill(kept.begin(), kept.end(), std::uint16_t{ 0xFFFF });
				for (const auto& rect : plan.clear)
					for (int y = rect.y0; y < rect.y1; ++y)
						std::fill(kept.begin() + y * kSize + rect.x0, kept.begin() + y * kSize + rect.x1, std::uint16_t{ 0xFFFF });
				const bool some = cache.record.PrepareDraws();
				std::vector<const Object*> live;
				for (const auto* shape : handed) {
					if (!some || cache.record.OnDraw(shape) == Cache::Rec::Target::kFrame) {
						live.push_back(shape);
						continue;
					}
					cache.record.Drawn();
					put(kept, shape);
				}
				typename Cache::Rec::Finish finish;
				cache.record.FinishDraws(finish);
				auto image = kept;
				for (const auto* shape : live)
					put(image, shape);
				std::vector<std::uint16_t> scratch(kSize * kSize, 0xFFFF);
				for (const auto* start : roots.each)
					for (const auto* shape : start->kids)
						put(scratch, shape);
				io_counts[1] += image != scratch;
				io_counts[2] += static_cast<std::int64_t>(live.size());
				++io_counts[3];
			}
			++io_counts[4];
			io_counts[5] += static_cast<std::int64_t>(a_lit.size());
		}
	}

	void Run(const std::string& a_folder, std::mt19937& a_rng)
	{
		std::ifstream bin(a_folder + "/geometry/meshes.bin", std::ios::binary);
		std::map<std::string, Mesh> meshes;
		std::string line;
		for (std::ifstream in(a_folder + "/geometry/meshes.jsonl"); std::getline(in, line);) {
			const Json j = Json::parse(line);
			if (!j.contains("stride") || !j.contains("vertices") || !j.contains("indices") || !j["vertices"].contains("offset") || !j["indices"].contains("offset"))
				continue;  // its shapes count as skipped
			const std::size_t stride = j["stride"], vertices = j["vertexCount"], triangles = j["triangleCount"];
			std::vector<char> bytes(vertices * stride);
			bin.seekg(j["vertices"]["offset"].get<std::int64_t>());
			bin.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
			Mesh mesh;
			mesh.positions.resize(vertices * 3);
			for (std::size_t i = 0; i < vertices; ++i)
				std::memcpy(&mesh.positions[i * 3], bytes.data() + i * stride, 12);
			mesh.indices.resize(triangles * 3);
			bin.seekg(j["indices"]["offset"].get<std::int64_t>());
			bin.read(reinterpret_cast<char*>(mesh.indices.data()), static_cast<std::streamsize>(mesh.indices.size() * 2));
			if (!bin) {
				std::printf("FAIL %s: meshes.bin does not hold what meshes.jsonl says\n", a_folder.c_str());
				++g_failures;
				return;
			}
			meshes.emplace(j["hash"].get<std::string>(), std::move(mesh));
		}
		std::vector<Shape> shapes;
		std::size_t skipped = 0;
		for (std::ifstream in(a_folder + "/geometry/shapes.jsonl"); std::getline(in, line);) {
			const Json j = Json::parse(line);
			const Json inputs = j.value("inputs", Json::object());
			const auto mesh = j.contains("mesh") && j["mesh"].contains("mesh") && j["mesh"]["mesh"].is_string() ? meshes.find(j["mesh"]["mesh"].get<std::string>()) : meshes.end();
			if (mesh == meshes.end() || !inputs.contains("worldBound") || inputs.value("skinned", false) || inputs.value("dynamic", false) || inputs.value("geometryType", 0) != 3 || !j.contains("world") || !j["world"].contains("rotate")) {
				++skipped;  // skinned and such never are in a kept map
				continue;
			}
			Shape shape{};
			shape.mesh = &mesh->second;
			shape.bound = { inputs["worldBound"][0], inputs["worldBound"][1], inputs["worldBound"][2], inputs["worldBound"][3] };
			for (int i = 0; i < 9; ++i)
				shape.rotate[i] = j["world"]["rotate"][i];
			for (int i = 0; i < 3; ++i)
				shape.translate[i] = j["world"]["translate"][i];
			shape.scale = j["world"]["scale"];
			shape.name = j.value("shape", "") + " of " + j.value("model", "");
			for (const auto& parent : j.value("parents", Json::array()))
				shape.shared |= parent.is_string() && parent.get<std::string>().find("Shared") != std::string::npos;
			float world[13];
			std::copy_n(shape.rotate, 9, world);
			std::copy_n(shape.translate, 3, world + 9);
			world[12] = shape.scale;
			Sphere own;
			shape.space = EngineScene::Around(shape.mesh->positions, own) ? EngineScene::Place(own, world, shape.bound) : Sphere{ 0, 0, 0, 1e30f };
			shapes.push_back(std::move(shape));
		}

		int outsideBound = 0, outsideReach = 0, noBound = 0;
		float worst = 0.0f;
		double larger = 0.0;
		for (const auto& shape : shapes) {
			float beyond = 0.0f, outside = 0.0f;
			const auto& p = shape.mesh->positions;
			for (std::size_t i = 0; i < p.size(); i += 3) {
				float w[3];
				shape.World(&p[i], w);
				const float d[3] = { w[0] - shape.bound.x, w[1] - shape.bound.y, w[2] - shape.bound.z };
				beyond = std::max(beyond, std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]) - shape.bound.r);
				const float e[3] = { w[0] - shape.space.x, w[1] - shape.space.y, w[2] - shape.space.z };
				outside = std::max(outside, std::sqrt(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]) - shape.space.r);
			}
			if (outside > 0.0f) {
				if (++outsideReach <= 5)
					std::printf("FAIL %s: a vertex %.3f units outside the space of %.1f\n", shape.name.c_str(), outside, shape.space.r);
				++g_failures;
			}
			if (!(shape.bound.r > 0.0f)) {
				++noBound;
				continue;
			}
			outsideBound += beyond > 0.5f;
			worst = std::max(worst, beyond);
			larger += shape.space.r / shape.bound.r;
		}
		const auto name = a_folder.substr(a_folder.find_last_of("/\\") + 1);
		std::printf("%s: %zu shapes (%zu never kept), %d without a bound; vertices outside the bound: %d shapes, at most %.2f units; outside its space: %d; the space is %.2f bounds on average\n",
			name.c_str(), shapes.size(), skipped, noBound, outsideBound, worst, outsideReach, larger / static_cast<double>(std::max<std::size_t>(shapes.size() - noBound, 1)));

		std::ifstream censusFile(a_folder + "/lights/census.json");
		const Json census = Json::parse(censusFile);
		for (const auto& l : census["lights"]) {
			Light light{ l.value("kind", ""), {}, l.value("radius", 0.0f) };
			if (light.kind.rfind("shadow-", 0) != 0)
				continue;
			if (light.kind == "shadow-hemi" && l.value("shadowMaps", 1) == 2)
				light.kind = "shadow-omni";
			for (int k = 0; k < 3; ++k)
				light.eye[k] = l["pos"][k];
			std::vector<const Shape*> lit;
			for (const auto& shape : shapes) {
				const float d[3] = { shape.bound.x - light.eye[0], shape.bound.y - light.eye[1], shape.bound.z - light.eye[2] };
				if (std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]) < std::min(light.radius, 6000.0f) + shape.bound.r)
					lit.push_back(&shape);
			}
			if (lit.empty())
				continue;
			std::int64_t differing = 0, again = 0, rounds = 0, cleared = 0, whole = 0;
			std::int64_t counts[6]{};  // listed again, differing, live draws, frames with a kept map, frames, shapes
			const float ways[3][3] = { { 0, 0, -1 }, { 0.6f, 0.0f, -0.8f }, { 0, 1, 0 } };
			for (const auto& way : ways) {
				const Map map = MakeMap(light, way);
				std::vector<std::vector<Fragment>> images;
				std::vector<Footprint> footprints;
				for (const auto* shape : lit) {
					images.push_back(Draw(*shape, map, std::min(light.radius, 8000.0f)));
					footprints.push_back(map.Of(shape->space));
				}
				Rooms(lit, images, map, a_rng, counts);
				std::vector<char> in(lit.size(), 1);
				const auto put = [&images](std::vector<std::uint16_t>& io_map, std::size_t a_shape) {
					for (const auto& f : images[a_shape])
						io_map[f.texel] = std::min(io_map[f.texel], f.depth);
				};
				std::vector<std::uint16_t> kept(kSize * kSize, 0xFFFF);
				for (std::size_t i = 0; i < lit.size(); ++i)
					put(kept, i);
				for (int round = 0; round < 60; ++round, ++rounds) {
					std::vector<Rect> rects;
					bool anywhere = false;
					for (unsigned n = 1 + a_rng() % 4; n > 0; --n) {
						const std::size_t which = a_rng() % lit.size();
						if (!in[which])
							continue;
						in[which] = 0;
						anywhere |= footprints[which].anywhere;
						rects.insert(rects.end(), footprints[which].rects, footprints[which].rects + footprints[which].count);
					}
					if (anywhere) {
						++whole;
						std::fill(kept.begin(), kept.end(), std::uint16_t{ 0xFFFF });
					}
					for (const auto& rect : rects) {
						cleared += rect.Area();
						for (int y = rect.y0; y < rect.y1; ++y)
							std::fill(kept.begin() + y * kSize + rect.x0, kept.begin() + y * kSize + rect.x1, std::uint16_t{ 0xFFFF });
					}
					for (std::size_t i = 0; i < lit.size(); ++i) {
						bool touches = anywhere || footprints[i].anywhere;
						for (int f = 0; f < footprints[i].count; ++f)
							for (const auto& rect : rects)
								touches |= footprints[i].rects[f].Overlaps(rect);
						if (in[i] && touches) {
							put(kept, i);
							++again;
						}
					}
					std::vector<std::uint16_t> scratch(kSize * kSize, 0xFFFF);
					for (std::size_t i = 0; i < lit.size(); ++i)
						if (in[i])
							put(scratch, i);
					differing += kept != scratch;
				}
			}
			if (differing || counts[1] || counts[3] * 10 < counts[4] * 8 || !counts[0])
				++g_failures;
			std::printf("  %s radius %.0f: %zu shapes in reach; %lld changes, %lld whole, else %.1f%% of the map cleared and %.0f shapes drawn again on average; %lld DIFFER\n", light.kind.c_str(),
				light.radius, lit.size(), static_cast<long long>(rounds), static_cast<long long>(whole), 100.0 * static_cast<double>(cleared) / static_cast<double>(rounds) / (kSize * kSize),
				static_cast<double>(again) / static_cast<double>(rounds), static_cast<long long>(differing));
			std::printf("    in twelve rooms: %lld of %lld frames with a kept map, %.0f of %.0f shapes drawn in one, %.0f entries listed again; %lld DIFFER\n", static_cast<long long>(counts[3]),
				static_cast<long long>(counts[4]), static_cast<double>(counts[2]) / static_cast<double>(std::max<std::int64_t>(counts[3], 1)), static_cast<double>(counts[5]) / static_cast<double>(counts[4]),
				static_cast<double>(counts[0]) / static_cast<double>(counts[4]), static_cast<long long>(counts[1]));
		}
	}
}

int main(int a_count, char** a_arguments)
{
	std::mt19937 rng(7);
	for (int i = 1; i < a_count; ++i)
		Run(a_arguments[i], rng);
	if (a_count < 2 || g_failures)
		std::printf("%d FAILED\n", a_count < 2 ? 1 : g_failures);
	else
		std::printf("all passed\n");
	return a_count < 2 || g_failures ? 1 : 0;
}
