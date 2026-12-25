// Offline proof of src/Utils/LightShadowRecord.h (and SteadyLight.h) on a model of the engine: a scene tree, its walk with the bound test, the draws,
// and a software shadow map. No game, no device.
//  A  every field that decides how an object looks, changed one at a time: the map of that very frame equals a map drawn from scratch
//  B  long random sequences (move, hide, attach, detach, free and reuse the memory, replace, reparent, reorder, flicker, light moves, buffer
//     rewrites), most of them with things that never stop: the same, in every frame
//  C  footprints: no texel of a shape inside a sphere lies outside the sphere's footprint, for spot, hemisphere and both halves of an omni map
//  D  a scene at rest draws no still object again; whatever has moved, however often, is back in the kept map within a second of rest.
//     In every frame of every sequence (CheckFrame): a shape that may be still, with nothing changed about it or the nodes above it for a second,
//     is in the kept map and is not drawn, whatever its siblings do
//  E  the marks (which light lights which shape) equal the engine's in every frame
//  F  the self-check's probes find an image that is wrong
//  G  SteadyLight: rest point, average, held radius
//  H  footprints follow the view in use; no plan outlives its record; MakeView
//  I  another thread changes the scene between the comparison, the walk and the draws: the next frame is right again
//  J  nodes that hand over what is not among their children (decals), nodes whose walk goes through the children in either order
//  K  the reasons for the game's way are the true ones
//  L  cells with rooms: the walk starts from a list the engine makes for each light and frame, in which nodes come again, hang below one another,
//     are hidden, come and go; the kept maps are in use all the same
// Build (x64 Native Tools prompt, in the repo): cl /std:c++20 /EHsc /O2 /W4 /WX /nologo /I src tools\light_shadow_record_test.cpp && light_shadow_record_test.exe
#include "Utils/LightShadowRecord.h"
#include "Utils/SteadyLight.h"

#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace
{
	int g_failures = 0;
	std::map<std::string, int> g_failed;
	void Check(bool a_ok, const char* a_what)
	{
		if (!a_ok && ++g_failures && ++g_failed[a_what] == 1)
			std::printf("FAIL %s\n", a_what);
	}

	using namespace LightShadow;

	// ---- the model scene ---------------------------------------------------------------------------------------------------------------------

	struct Thing
	{
		bool shape = false;
		bool hidden = false;
		Sphere bound;
		std::vector<const Thing*> kids;
		Thing* parent = nullptr;
		// node
		int kindFlags = 0;
		int active = -1;   // switch node: the child the walk goes to
		bool turns = false;                 // the walk goes through the children in either order (NiBSPNode)
		bool ownWalk = false;               // the walk goes through `effects`, not through the children (BGSDecalNode)
		bool known = true;                  // ... and the scene says so
		std::vector<const Thing*> effects;
		float fade = 1.0f; // 0: the walk turns back
		// shape: the look
		int mesh = 0, texture = 0, flags = 0, alpha = 0, lod = 0;
		float uv = 0.0f, material = 1.0f, scale = 1.0f;
		float spread = 1.0f;  // how far the mesh goes, in radii of the bound: more than 1 for a bound that is too tight
		bool casts = true;
		bool skinned = false;
		std::uint32_t mark = 0;
		float swell = 0.0f;       // node: its bound is larger than its children by this
		float away = 0.0f;        // ... and lies this far from them
		bool freed = false;       // nobody may look at it
		std::uint32_t serial = 0; // of the object at this address
	};

	int g_meshWrites = 0;                 // meshes rewritten in place in this frame, by id
	std::set<int> g_written;
	std::map<int, int> g_meshVersion;     // what a rewritten mesh looks like: not visible to the record's fields
	std::uint32_t g_marks = 0;

	struct Model
	{
		using Object = const Thing*;
		struct NodeState
		{
			bool hidden = false;
			int kindFlags = 0, active = -1;
			bool fadedOut = false;
			bool ownWalk = false;  // as far as the scene says
			bool turns = false, root = false;
		};
		struct ShapeState
		{
			bool hidden = false;
			Sphere bound;
			int mesh = 0, texture = 0, flags = 0, alpha = 0, lod = 0;
			float uv = 0.0f, scale = 1.0f;
			bool solid = true, casts = true;
			float spread = 1.0f;
			std::shared_ptr<bool> measured;
			bool root = false;
		};
		/// In the engine the fields of one kind are not there in the other.
		static void Kind(Object a_object, bool a_shape) { Check(Alive(a_object)->shape == a_shape, "an object is read as what it is"); }
		static Object Alive(Object a_object) { Check(!a_object->freed, "C nothing that was freed is looked at"); return a_object; }
		static bool IsShape(Object a_object) { return Alive(a_object)->shape; }
		static std::uint8_t Unkept(Object a_object) { return Alive(a_object)->shape && a_object->skinned ? std::uint8_t{ 3 } : a_object->ownWalk && a_object->known ? kOwnWalk : kMayBeStill; }
		static Object Parent(Object a_object) { return Alive(a_object)->parent; }
		static bool Hidden(Object a_object) { return Alive(a_object)->hidden; }
		static std::span<const Object> Kids(Object a_object) { Kind(a_object, false); return { a_object->kids.data(), a_object->kids.size() }; }
		static Sphere BoundOf(Object a_object) { return Alive(a_object)->bound; }
		static Sphere SpaceOf(const Sphere& a_bound, float a_size) { return { a_bound.x, a_bound.y, a_bound.z, a_bound.r * a_size + 0.01f }; }
		static Sphere Space(const ShapeState& s) { return *s.measured ? SpaceOf(s.bound, s.scale * s.spread) : Sphere{ 0, 0, 0, 1e30f }; }
		static Sphere SpaceNow(Object a) { Kind(a, true); return SpaceOf(a->bound, a->scale * a->spread); }
		static std::uint32_t SpaceVersion(const ShapeState& s) { return *s.measured; }
		static bool Measured(const ShapeState& s) { return *s.measured; }
		static bool Measure(Object a, const ShapeState& s) { Kind(a, true); return *s.measured = ++measures % 3 == 0; }
		static inline int measures = 0;
		static bool ByPlace(const NodeState& s) { return s.active >= 0 || s.turns; }
		static void ReadClass(Object a, NodeState& o) { o = {}; o.ownWalk = Alive(a)->ownWalk && a->known; }
		static bool SameClass(Object a, const NodeState& s) { return !Alive(a)->shape && s.ownWalk == (a->ownWalk && a->known); }
		static void ReadClass(Object a, ShapeState& o) { Kind(a, true); o = {}; }
		static bool SameClass(Object a, const ShapeState&) { return Alive(a)->shape; }
		static std::string Difference(Object a, const ShapeState&) { Alive(a); return "a field"; }
		static void Read(Object a, NodeState& o, bool a_root)
		{
			Kind(a, false);
			o = { a->hidden && !a_root, a->kindFlags, a->active, a->fade <= 0.0f, a->ownWalk && a->known, a->turns, a_root };
		}
		static bool Same(Object a, const NodeState& s)
		{
			return !Alive(a)->shape && (a->hidden && !s.root) == s.hidden && a->kindFlags == s.kindFlags && a->active == s.active && (a->fade <= 0.0f) == s.fadedOut && a->turns == s.turns;
		}
		static void Read(Object a, ShapeState& o, bool a_root)
		{
			Kind(a, true);
			o = { a->hidden && !a_root, a->bound, a->mesh, a->texture, a->flags, a->alpha, a->lod, a->uv, a->scale, a->material >= 1.0f, a->casts, a->spread, std::make_shared<bool>(false), a_root };
		}
		static bool Same(Object a, const ShapeState& s)
		{
			if (!Alive(a)->shape || a->skinned || a->spread != s.spread)
				return false;
			Kind(a, true);
			return (a->hidden && !s.root) == s.hidden && std::memcmp(&a->bound, &s.bound, sizeof(Sphere)) == 0 && a->mesh == s.mesh && a->texture == s.texture && a->flags == s.flags &&
			       a->alpha == s.alpha && a->lod == s.lod && a->uv == s.uv && a->scale == s.scale && (a->material >= 1.0f) == s.solid && a->casts == s.casts && !g_written.contains(a->mesh);
		}
		static void Mark(Object a, std::uint32_t a_bit)
		{
			const_cast<Thing*>(Alive(a))->mark |= a_bit;
			++g_marks;
		}
		static std::uint8_t Unkept(Object a_object, bool a_isShape) { Check(IsShape(a_object) == a_isShape, "an object is asked for as what it is"); return Unkept(a_object); }
		static void PrefetchNew(Object) {}
		static void PrefetchNode(Object) {}
		static void PrefetchShape(Object, const ShapeState&) {}
	};

	// ---- the model light ---------------------------------------------------------------------------------------------------------------------

	constexpr int kSize = 64;
	using Image = std::vector<std::uint16_t>;

	struct Light
	{
		float eye[3]{};
		float radius = 100.0f;
		int kind = 0;  // 0 spot (looking along +z), 1 hemisphere, 2 omni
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
			if (a_light.kind == 0)
				v.matrix[3][2] = 1.0f;  // w = z: a 90 degree cone
			else
				v.matrix[3][3] = 1.0f;
			v.viewport[1] = i ? kSize / 2.0f : 0.0f;
			v.viewport[2] = kSize;
			v.viewport[3] = map.count == 2 ? kSize / 2.0f : kSize;
		}
		return map;
	}

	/// The walk's bound test.
	bool Reaches(const Light& a_light, const Sphere& a_bound)
	{
		const float p[3] = { a_bound.x - a_light.eye[0], a_bound.y - a_light.eye[1], a_bound.z - a_light.eye[2] };
		if (std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]) > a_light.radius + a_bound.r)
			return false;
		if (a_light.kind == 0) {
			const float s = 0.70710678f;
			return (p[2] - p[0]) * s > -a_bound.r && (p[2] + p[0]) * s > -a_bound.r && (p[2] - p[1]) * s > -a_bound.r && (p[2] + p[1]) * s > -a_bound.r;
		}
		return a_light.kind == 2 || p[2] > -a_bound.r;
	}

	/// Points on a shape, all inside its bound; which ones, and how deep, depends on every part of its look.
	template <class Plot>
	void Points(const Thing& a_shape, const Plot& a_plot)
	{
		std::uint32_t seed = static_cast<std::uint32_t>(a_shape.mesh * 7919 + g_meshVersion[a_shape.mesh] * 104729 + a_shape.lod * 31 + 1);
		const std::uint32_t holes = static_cast<std::uint32_t>(a_shape.texture * 13 + a_shape.alpha * 17 + a_shape.flags * 3 + static_cast<int>(a_shape.uv * 64.0f));
		for (int i = 0; i < 48; ++i) {
			const auto next = [&seed] { return static_cast<float>((seed = seed * 1664525u + 1013904223u) >> 8) / 16777216.0f * 2.0f - 1.0f; };
			float d[3] = { next(), next(), next() };
			const float length = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
			if (length > 1.0f)
				for (float& c : d)
					c /= length;
			if (((static_cast<std::uint32_t>(i) * 2654435761u >> 7) + holes) % 5 == 0)
				continue;  // cut out
			const float size = a_shape.bound.r * a_shape.scale * a_shape.spread;
			a_plot(a_shape.bound.x + d[0] * size, a_shape.bound.y + d[1] * size, a_shape.bound.z + d[2] * size);
		}
	}

	bool Project(const View& a_view, float a_radius, const float (&a_world)[3], float& o_x, float& o_y, float& o_depth)
	{
		const float p[3] = { a_world[0] - a_view.eye[0], a_world[1] - a_view.eye[1], a_world[2] - a_view.eye[2] };
		const float length = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
		float x, y;
		if (a_view.kind == View::Kind::kPerspective) {
			if (p[2] <= 0.01f)
				return false;
			x = p[0] / p[2], y = p[1] / p[2];
		} else {
			if (length <= 0.0f || p[2] * a_view.side < 0.0f)
				return false;  // the other hemisphere: discarded by the pixel shader
			const float z = p[2] / length + a_view.side;
			x = p[0] / length / z, y = p[1] / length / z;
		}
		if (x < -1.0f || x > 1.0f || y < -1.0f || y > 1.0f)
			return false;
		o_x = a_view.viewport[0] + (x * 0.5f + 0.5f) * a_view.viewport[2];
		o_y = a_view.viewport[1] + (0.5f - y * 0.5f) * a_view.viewport[3];
		o_depth = length / a_radius;
		return true;
	}

	void DrawShape(const Thing& a_shape, const Light& a_light, const Map& a_map, Image& io_image)
	{
		if (!a_shape.casts || a_shape.material < 1.0f)
			return;
		for (std::uint32_t v = 0; v < a_map.count; ++v)
			Points(a_shape, [&](float wx, float wy, float wz) {
				float x, y, depth;
				if (!Project(a_map.views[v], a_light.radius, { wx, wy, wz }, x, y, depth) || depth > 1.0f)
					return;
				const int ix = std::min(static_cast<int>(x), kSize - 1), iy = std::min(static_cast<int>(y), kSize - 1);
				auto& texel = io_image[static_cast<std::size_t>(iy) * kSize + ix];
				texel = std::min(texel, static_cast<std::uint16_t>(depth * 65535.0f));
			});
	}

	using Rec = Record<Model>;
	bool g_turned = false;  // which way `turns` nodes are walked in this frame
	std::function<void(const Thing*)> g_inWalk;  // another thread, while the walk is at an object

	/// The engine's walk (BSCullingProcess::Process1, NiNode::OnVisible): a hidden child is not come to; a_rec answers in front of every other.
	/// a_leaveOut: what an earlier walk of the frame handed over.
	void Walk(const Thing* a_thing, const Light& a_light, Rec* a_rec, std::vector<const Thing*>& o_shapes, const std::set<const Thing*>* a_leaveOut = nullptr)
	{
		Check(!a_thing->freed, "the model does not walk to what is freed");
		typename Rec::Step step;
		step.forward = true;
		if (a_rec)
			step = a_rec->Enter(a_thing);
		if (g_inWalk)
			g_inWalk(a_thing);
		if (step.forward && Reaches(a_light, a_thing->bound)) {
			if (a_thing->shape) {
				if (!(a_leaveOut && a_leaveOut->contains(a_thing)) && (!a_rec || a_rec->Append(a_thing)))
					o_shapes.push_back(a_thing);
			} else if (a_thing->ownWalk) {
				for (const auto* effect : a_thing->effects)
					if (!effect->hidden)
						Walk(effect, a_light, a_rec, o_shapes, a_leaveOut);
			} else if (a_thing->fade > 0.0f) {
				const int all = static_cast<int>(a_thing->kids.size()), count = a_thing->turns ? std::min(all, 2) : all;  // NiBSPNode: what is in the first two places
				for (int n = 0; n < count; ++n) {
					const int i = a_thing->turns && g_turned ? count - 1 - n : n;
					if (a_thing->kids[i] && !a_thing->kids[i]->hidden && (a_thing->active < 0 || a_thing->active == i))
						Walk(a_thing->kids[i], a_light, a_rec, o_shapes, a_leaveOut);
				}
			}
		}
		if (a_rec)
			a_rec->Leave(step);
	}

	/// What the engine wrote down for the light and the frame, as it did: with nodes that come again. Empty: it walks the root.
	std::vector<const Thing*> g_list;
	bool g_nowhere = false;  // the walk goes to nothing

	/// The whole walk (1412D6BB0). The first entry, or the root without a list, goes through a function that passes by what is hidden (140D516D7,
	/// 140C57140); the others do not (140D51718).
	void WalkAll(const Thing* a_root, const Light& a_light, Rec* a_rec, std::vector<const Thing*>& o_shapes, const std::set<const Thing*>* a_leaveOut = nullptr)
	{
		if (g_nowhere)
			return;
		if (g_list.empty() && !a_root->hidden)
			Walk(a_root, a_light, a_rec, o_shapes, a_leaveOut);
		for (std::size_t i = 0; i < g_list.size(); ++i)
			if (i || !g_list[i]->hidden)
				Walk(g_list[i], a_light, a_rec, o_shapes, a_leaveOut);
	}

	struct Key
	{
		float eye[3];
		float radius;
		int kind;
		std::uint64_t rooms;
	};
	using Cache = LightCache<Model, Key>;

	struct Totals
	{
		int frames = 0, keptFrames = 0, paintAll = 0, parts = 0, stillDraws = 0, liveDraws = 0, probes = 0, probeRounds = 0, again = 0;
	};

	/// What LightShadowCache does with a light in a frame, on images.
	struct Rig
	{
		Cache cache;
		Image kept = Image(kSize * kSize, 0xFFFF), probe = Image(kSize * kSize, 0xFFFF);
		std::uint32_t cursor = 0;
		bool probing = false;
		bool probesOn = false;
		bool probeMismatch = false;
		int odd = 0;                                  // probes that were not drawn as recorded though nothing changed
		std::unordered_set<const Thing*> live;        // drawn into this frame's own map
		Totals totals;
		std::uint64_t rooms = 0;
		std::function<void()> beforeWalk, betweenWalks, beforeDraws, afterDraws;  // another thread of the game
		bool mayBegin = true;
		std::uint32_t again = 0;  // entries of the list that had come before

		/// Returns the light's map of this frame.
		Image Frame(const Thing* a_root, const Light& a_light, std::uint32_t a_frame, double a_now)
		{
			Key key;
			std::memset(&key, 0, sizeof(key));
			std::copy_n(a_light.eye, 3, key.eye);
			key.radius = a_light.radius, key.kind = a_light.kind, key.rooms = rooms;
			const Map map = MakeMap(a_light);
			static LightShadow::Roots<const Thing*> roots;
			RootsOf<const Thing*>(g_list, a_root, [](const Thing* a_thing) { return a_thing->hidden; }, roots);
			again = roots.again;
			auto& plan = cache.Begin(key, roots, a_frame, a_now, 1u, mayBegin);
			auto& rec = cache.record;
			const bool quiet = plan.kept && !plan.paintAll && plan.clear.empty();
			bool probesLeft = true;
			if (probesOn && quiet) {
				if (!probing) {
					probing = true;
					cursor = 0;
					std::fill(probe.begin(), probe.end(), std::uint16_t{ 0xFFFF });
				}
				probesLeft = rec.SelectProbes(cursor, 7);
			}
			if (beforeWalk)
				beforeWalk();
			std::vector<const Thing*> shapes;
			const bool recorded = plan.walk != Cache::Walk::kPlain;
			WalkAll(a_root, a_light, recorded ? &rec : nullptr, shapes);
			if (const auto next = recorded ? cache.AfterWalk() : Cache::Next::kDone; next != Cache::Next::kDone) {
				// Walked again; what the first walk handed over stays, and is not handed over twice.
				const std::set<const Thing*> handed(shapes.begin(), shapes.end());
				if (betweenWalks)
					betweenWalks();
				WalkAll(a_root, a_light, next == Cache::Next::kMore ? &rec : nullptr, shapes, &handed);
				if (next == Cache::Next::kMore)
					cache.AfterSecondWalk();
				++totals.again;
			}
			live.clear();
			for (const auto* shape : shapes)
				const_cast<Thing*>(shape)->mark |= 1u;  // the engine marks what it is handed
			cache.SetMap(map);
			++totals.frames;
			std::vector<char> registered;  // the engine decides whether to draw at the end of the walk
			for (const auto* shape : shapes)
				registered.push_back(shape->casts && shape->material >= 1.0f);
			if (beforeDraws)
				beforeDraws();
			Image image(kSize * kSize, 0xFFFF);
			if (!plan.kept) {
				for (const auto* shape : shapes)
					DrawShape(*shape, a_light, map, image);
				return image;
			}
			++totals.keptFrames;
			totals.paintAll += plan.paintAll;
			totals.parts += static_cast<int>(plan.clear.size());
			if (plan.paintAll)
				std::fill(kept.begin(), kept.end(), std::uint16_t{ 0xFFFF });
			for (const auto& rect : plan.clear)
				for (int y = rect.y0; y < rect.y1; ++y)
					std::fill_n(kept.begin() + static_cast<std::ptrdiff_t>(y) * kSize + rect.x0, rect.x1 - rect.x0, std::uint16_t{ 0xFFFF });
			const bool some = rec.PrepareDraws();
			const bool painted = plan.paintAll || !plan.clear.empty() || rec.Paints();
			for (std::size_t i = 0; i < shapes.size(); ++i) {
				const auto* shape = shapes[i];
				if (!registered[i])
					continue;  // the engine makes no draw
				const auto target = some ? rec.OnDraw(shape) : Rec::Target::kFrame;
				if (target != Rec::Target::kFrame)
					rec.Drawn();
				switch (target) {
				case Rec::Target::kKept:
					DrawShape(*shape, a_light, map, kept);
					++totals.stillDraws;
					Check(painted, "draws for the kept map are announced");
					break;
				case Rec::Target::kProbe:
					DrawShape(*shape, a_light, map, probe);
					++totals.probes;
					break;
				default:
					DrawShape(*shape, a_light, map, image);
					live.insert(shape);
					++totals.liveDraws;
				}
			}
			if (afterDraws)
				afterDraws();
			Rec::Finish finish;
			rec.FinishDraws(finish);
			odd += static_cast<int>(finish.odd.size() + finish.overlooked);
			if (painted || !finish.changed.empty() || !finish.odd.empty() || finish.overlooked) {
				probing = false;
			} else if (probesOn && !probesLeft) {
				++totals.probeRounds;
				probeMismatch |= probe != kept;
				probing = false;
			}
			for (std::size_t i = 0; i < image.size(); ++i)
				image[i] = std::min(image[i], kept[i]);
			return image;
		}
	};

	Image FromScratch(const Thing* a_root, const Light& a_light, std::vector<const Thing*>* o_shapes = nullptr)
	{
		std::vector<const Thing*> shapes;
		WalkAll(a_root, a_light, nullptr, shapes);
		Image image(kSize * kSize, 0xFFFF);
		const Map map = MakeMap(a_light);
		for (const auto* shape : shapes)
			DrawShape(*shape, a_light, map, image);
		if (o_shapes)
			*o_shapes = std::move(shapes);
		return image;
	}

	// ---- a world to disturb ------------------------------------------------------------------------------------------------------------------

	struct World
	{
		std::mt19937 rng;
		std::vector<std::unique_ptr<Thing>> things;
		std::vector<Thing*> free;  // memory that is used again
		std::uint32_t serials = 0;
		Thing* root = nullptr;
		std::vector<Thing*> rooms, refs, shapes;

		explicit World(std::uint32_t a_seed) :
			rng(a_seed) {}
		float F(float a_low, float a_high) { return std::uniform_real_distribution<float>(a_low, a_high)(rng); }
		int I(int a_count) { return static_cast<int>(rng() % static_cast<std::uint32_t>(a_count)); }

		Thing* New(bool a_shape)
		{
			Thing* thing;
			if (!free.empty() && I(3)) {
				thing = free.back();
				free.pop_back();
				*thing = {};
			} else {
				things.push_back(std::make_unique<Thing>());
				thing = things.back().get();
			}
			thing->shape = a_shape;
			thing->serial = ++serials;
			return thing;
		}
		/// A detached thing with all below it. Its memory may be something else from now on.
		void Free(Thing* a_thing)
		{
			for (const auto* kid : a_thing->kids)
				if (kid && kid->parent == a_thing)
					Free(const_cast<Thing*>(kid));
			std::erase(refs, a_thing);
			std::erase(shapes, a_thing);
			*a_thing = {};
			a_thing->freed = true;
			free.push_back(a_thing);
		}
		static void Attach(Thing* a_parent, Thing* a_kid)
		{
			a_kid->parent = a_parent;
			for (auto& slot : a_parent->kids)
				if (!slot) {
					slot = a_kid;
					return;
				}
			a_parent->kids.push_back(a_kid);
		}
		static void Detach(Thing* a_kid)
		{
			for (auto& slot : a_kid->parent->kids)
				if (slot == a_kid)
					slot = nullptr;  // the engine leaves the hole
			a_kid->parent = nullptr;
		}
		Thing* NewShape(float x, float y, float z)
		{
			auto* s = New(true);
			s->bound = { x, y, z, F(0.5f, 9.0f) };
			s->mesh = I(1000), s->texture = I(50), s->flags = I(4), s->alpha = I(3), s->lod = I(2);
			s->casts = I(6) != 0;
			s->skinned = I(12) == 0;
			s->spread = I(5) == 0 ? F(1.0f, 3.0f) : 1.0f;
			shapes.push_back(s);
			return s;
		}
		Thing* NewRef()
		{
			auto* n = New(false);
			const float x = F(-80, 80), y = F(-80, 80), z = F(-60, 110);
			Fill(n, x, y, z, 0);
			refs.push_back(n);
			return n;
		}
		/// Shapes and nodes of every kind below a node, mixed.
		void Fill(Thing* a_node, float x, float y, float z, int a_depth)
		{
			for (int i = 1 + I(4); i > 0; --i) {
				if (a_depth < 3 && I(4) == 0) {
					auto* at = New(false);
					Attach(a_node, at);
					Fill(at, x, y, z, a_depth + 1);
					switch (I(8)) {
					case 0:
					case 1: at->active = 0; break;
					case 2: at->turns = true; break;
					case 3:  // a walk of its own, to shapes that hang below it
						at->ownWalk = true, at->known = I(2) == 0;
						for (const auto* kid : at->kids)
							if (kid && kid->shape)
								at->effects.push_back(kid);
						break;
					default: break;
					}
				} else {
					Attach(a_node, NewShape(x + F(-8, 8), y + F(-8, 8), z + F(-8, 8)));
				}
			}
		}
		/// Things that go on for a long time.
		struct Habit
		{
			Thing* thing;
			std::uint32_t serial;
			int kind, period;
			Thing* part = nullptr;
			std::uint32_t partSerial = 0;
		};
		std::vector<Habit> habits;
		static constexpr int kHabits = 9;
		void AddHabit(int a_kind)
		{
			auto* ref = AnyRef(true);
			auto* s = AnyShape();
			auto* thing = a_kind == 0 || a_kind == 4 ? s : a_kind == 1 || a_kind == 5 || a_kind == 6 ? (s->parent ? s->parent : ref) : a_kind == 8 ? rooms[I(3)] : ref;
			if (thing)
				habits.push_back({ thing, thing->serial, a_kind, 1 + I(40) });
		}
		void Habits(std::uint32_t a_frame)
		{
			std::erase_if(habits, [](const Habit& h) { return h.thing->freed || h.thing->serial != h.serial; });
			for (auto& h : habits) {
				auto* t = h.thing;
				const bool now = a_frame % static_cast<std::uint32_t>(h.period) == 0;
				switch (h.kind) {
				case 0: if (t->shape) t->scale = 0.5f + static_cast<float>(a_frame % 97) * 0.004f; break;                            // spins
				case 1: t->swell = static_cast<float>(a_frame % 5) * 0.7f; break;                                                     // only its bound changes
				case 2: if (a_frame % 170 < 60) Move(t, a_frame % 340 < 170 ? 0.1f : -0.1f, 0.0f, 0.0f); break;                       // starts and stops
				case 3:                                                                                                               // something comes and goes below it
				case 8:
					if (!now || t->shape)
						break;
					if (h.part && !h.part->freed && h.part->serial == h.partSerial && h.part->parent == t) {
						Detach(h.part);
						Free(h.part);
						h.part = nullptr;
					} else {
						auto* part = NewShape(t->bound.x, t->bound.y, t->bound.z);
						Attach(t, part);
						h.part = part, h.partSerial = part->serial;
					}
					break;
				case 4: if (now) t->hidden = !t->hidden; break;
				case 5: if (now && !t->shape) t->active = t->active < 0 ? 0 : -1; break;
				case 6: if (now && !t->shape) t->kindFlags ^= 1; break;
				case 7: if (now) t->hidden = !t->hidden; break;
				}
			}
		}
		/// A decal node as the game builds it: it hands over the shape of its effect, which hangs below another node of its own.
		Thing* AddDecal(bool a_known)
		{
			auto* decals = New(false);
			decals->ownWalk = true, decals->known = a_known;
			auto* holder = New(false);
			Attach(decals, holder);
			auto* shape = NewShape(F(-40, 40), F(-40, 40), F(20, 80));
			shape->skinned = false, shape->casts = true;
			Attach(holder, shape);
			decals->effects.push_back(shape);
			Attach(rooms[I(3)], decals);
			return decals;
		}
		void Build(int a_refs)
		{
			root = New(false);
			for (int i = 0; i < 3; ++i) {
				auto* room = New(false);
				Attach(root, room);
				rooms.push_back(room);
			}
			for (int i = 0; i < a_refs; ++i) {
				auto* ref = NewRef();
				Attach(rooms[I(3)], ref);
				ref->hidden = I(10) == 0;
				ref->turns = I(6) == 0;
			}
			Bounds(root);
		}
		static Sphere Merge(const Sphere& a, const Sphere& b)
		{
			if (a.r <= 0.0f)
				return b;
			const float d[3] = { b.x - a.x, b.y - a.y, b.z - a.z };
			const float distance = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
			if (distance + b.r <= a.r)
				return a;
			if (distance + a.r <= b.r)
				return b;
			const float r = (distance + a.r + b.r) * 0.5f * 1.0001f, t = distance > 0.0f ? (r - a.r) / distance : 0.0f;
			return { a.x + d[0] * t, a.y + d[1] * t, a.z + d[2] * t, r };
		}
		static void Bounds(Thing* a_node)
		{
			if (a_node->shape)
				return;
			Sphere bound;
			for (const auto* kid : a_node->kids)
				if (kid) {
					Bounds(const_cast<Thing*>(kid));
					if (kid->bound.r > 0.0f)
						bound = Merge(bound, kid->bound);
				}
			bound.r += bound.r > 0.0f ? a_node->swell : 0.0f;
			bound.x += a_node->away;
			a_node->bound = bound;
		}
		Thing* AnyRef(bool a_attached)
		{
			for (int tries = 0; tries < 50; ++tries)
				if (auto* ref = refs[I(static_cast<int>(refs.size()))]; (ref->parent != nullptr) == a_attached)
					return ref;
			return nullptr;
		}
		Thing* AnyShape()
		{
			for (int tries = 0; tries < 200; ++tries) {
				auto* s = shapes[I(static_cast<int>(shapes.size()))];
				const Thing* top = s;
				while (top->parent)
					top = top->parent;
				if (top == root && s->shape)
					return s;
			}
			return shapes[0];
		}
		static void Move(Thing* a_thing, float x, float y, float z)
		{
			a_thing->bound.x += x, a_thing->bound.y += y, a_thing->bound.z += z;
			for (auto* kid : a_thing->kids)
				if (kid)
					Move(const_cast<Thing*>(kid), x, y, z);
		}

		static constexpr int kChanges = 24;
		void Change(int a_what)
		{
			auto* s = AnyShape();
			auto* ref = AnyRef(true);
			switch (a_what) {
			case 0: Move(ref ? ref : s, F(-6, 6), F(-6, 6), F(-6, 6)); break;
			case 1: Move(s, F(-6, 6), F(-6, 6), F(-6, 6)); break;
			case 2: s->hidden = !s->hidden; break;
			case 3: if (ref) ref->hidden = !ref->hidden; break;
			case 4: if (ref) Detach(ref); break;
			case 5: if (auto* loose = AnyRef(false)) Attach(rooms[I(3)], loose); break;
			case 6: Attach(rooms[I(3)], NewRef()); break;
			case 7: if (ref) { Detach(ref); Attach(rooms[I(3)], ref); } break;
			case 8: s->mesh = I(1000); break;
			case 9: s->texture = I(50); break;
			case 10: s->flags = I(4); break;
			case 11: s->alpha = I(3); break;
			case 12: s->lod ^= 1; break;
			case 13: s->uv = F(0, 1); break;
			case 14: s->material = s->material < 1.0f ? 1.0f : 0.5f; break;
			case 15: s->casts = !s->casts; break;
			case 16: s->scale = F(0.3f, 1.0f); break;
			case 17: s->bound.r = F(0.5f, 9.0f); break;
			case 18: if (ref) ref->fade = ref->fade > 0.0f ? 0.0f : 1.0f; break;
			case 19: if (s->parent && !s->parent->shape) { auto* p = s->parent; p->active = p->active < 0 ? I(static_cast<int>(p->kids.size())) : -1; } break;
			case 22: if (ref) { Detach(ref); Free(ref); } break;
			case 23: if (ref) { Detach(ref); Free(ref); Attach(rooms[I(3)], NewRef()); } break;  // most likely where the last one was
			case 21:  // another object, of the other kind, at the same address
				if (I(2) || !ref || ref->shape) {
					auto* kid = NewShape(s->bound.x, s->bound.y, s->bound.z);
					*s = Thing{ .bound = s->bound, .parent = s->parent, .serial = s->serial };
					Attach(s, kid);
				} else {
					for (auto* kid : ref->kids)
						if (kid)
							const_cast<Thing*>(kid)->parent = nullptr;
					*ref = Thing{ .shape = true, .bound = ref->bound, .parent = ref->parent, .serial = ref->serial };
					ref->mesh = I(1000);
				}
				break;
			case 20: { auto& kids = rooms[I(3)]->kids; std::shuffle(kids.begin(), kids.end(), rng); } break;
			}
		}
	};

	/// A cell with rooms, and what the engine writes down in it for a light (1412BEAE0): each room the light sees, and after it the node it shares
	/// with each neighbour (so twice if that is seen too); a node that belongs to no room; what is always drawn, wherever it hangs.
	struct Cell
	{
		World& world;
		std::vector<Thing*> shared;  // [i]: of the rooms i and i + 1
		Thing* outside;
		std::vector<std::pair<Thing*, std::uint32_t>> always;
		std::vector<char> seen;
		bool twice = false, backwards = false, none = false, left = false;

		explicit Cell(World& a_world) :
			world(a_world), seen(a_world.rooms.size(), 1)
		{
			for (std::size_t i = 0; i <= world.rooms.size(); ++i) {
				auto* node = world.New(false);
				World::Attach(world.root, node);
				for (int n = 0; n < 4; ++n)
					World::Attach(node, world.NewRef());
				(i + 1 < world.rooms.size() ? shared.emplace_back() : outside) = node;
			}
			for (int n = 0; n < 3; ++n)
				Always();
			World::Bounds(world.root);
			Write();
		}
		~Cell() { g_list.clear(); }
		void Always()
		{
			if (auto* thing = world.I(4) ? world.AnyRef(true) : world.AnyShape())
				always.push_back({ thing, thing->serial });
		}
		void Write()
		{
			if (!std::exchange(left, false))
				g_list.clear();
			else  // not drawn in the last frame: what the light was given stays
				std::erase_if(g_list, [](const Thing* a_thing) { return a_thing->freed; });
			if (none)
				return;
			for (std::size_t n = 0; n < seen.size(); ++n) {
				const std::size_t i = backwards ? seen.size() - 1 - n : n;
				if (!seen[i])
					continue;
				g_list.push_back(world.rooms[i]);
				if (i)
					g_list.push_back(shared[i - 1]);
				if (i < shared.size())
					g_list.push_back(shared[i]);
			}
			if (seen[0])
				g_list.push_back(outside);
			std::erase_if(always, [](const auto& a_entry) { return a_entry.first->freed || a_entry.first->serial != a_entry.second; });
			for (const auto& entry : always)
				g_list.push_back(entry.first);
			if (std::exchange(twice, false))
				g_list.insert(g_list.end(), g_list.begin(), g_list.end());
		}
		static constexpr int kChanges = 11;
		void Change(int a_what)
		{
			auto& rng = world.rng;
			switch (a_what) {
			case 9: left = true; break;
			case 10: if (!g_list.empty()) { auto* t = const_cast<Thing*>(g_list[0]); t->hidden = !t->hidden; } break;
			case 0: seen[rng() % seen.size()] ^= 1; break;  // a door
			case 1: twice = true; break;
			case 2: backwards = !backwards; break;
			case 3: none = !none; break;
			case 4: Always(); break;
			case 5: if (!always.empty()) always.erase(always.begin() + static_cast<std::ptrdiff_t>(rng() % always.size())); break;
			case 6: if (!g_list.empty()) { auto* t = const_cast<Thing*>(g_list[rng() % g_list.size()]); t->hidden = !t->hidden; } break;
			case 7:  // from a room to what it shares, or back
			case 8:
				if (auto* ref = world.AnyRef(true)) {
					World::Detach(ref);
					World::Attach(rng() % 2 ? shared[rng() % shared.size()] : world.rooms[rng() % world.rooms.size()], ref);
				}
				break;
			}
		}
	};

	/// How long nothing has changed about a shape and the nodes above it (their bounds and their other children do not count), worked out from the
	/// scene alone.
	struct Quiet
	{
		struct Seen
		{
			std::uint64_t hash = 0;
			double since = 0.0;
		};
		std::unordered_map<const Thing*, Seen> shapes;
		std::uint32_t restarts = 0;
		double keptSince = 0.0;
		int checked = 0;

		static std::vector<const Thing*> Path(const Thing* a_thing)
		{
			std::vector<const Thing*> path;
			for (; a_thing; a_thing = a_thing->parent)
				path.push_back(a_thing);
			return path;
		}
		/// Before the frame, with the shapes the light reaches in it.
		void Look(const std::vector<const Thing*>& a_shapes, double a_now)
		{
			std::unordered_map<const Thing*, Seen> next;
			for (const auto* shape : a_shapes) {
				std::uint64_t h = 1469598103934665603ull;
				const auto mix = [&h](const auto&... v) { ((h = (h ^ std::hash<std::remove_cvref_t<decltype(v)>>{}(v)) * 1099511628211ull, h ^= h >> 29), ...); };
				const Thing& s = *shape;
				const auto hidden = [](const Thing* a_thing) { return a_thing->hidden && std::find(g_list.begin(), g_list.end(), a_thing) == g_list.end(); };
				mix(s.serial, hidden(shape), s.bound.x, s.bound.y, s.bound.z, s.bound.r, s.mesh, s.texture, s.flags, s.alpha, s.lod, s.uv, s.material >= 1.0f, s.scale, s.spread, s.casts, s.skinned);
				if (g_written.contains(s.mesh))
					mix(a_now);
				bool foreign = s.skinned;
				for (int listed = 0; const auto* node : Path(shape))  // what hangs below a root that hangs below another root is drawn in every frame
					foreign |= std::find(g_list.begin(), g_list.end(), node) != g_list.end() && ++listed > 1;
				for (const auto* node = s.parent; node; node = node->parent) {
					mix(node, node->serial, hidden(node), node->turns, node->kindFlags, node->active, node->fade > 0.0f);
					foreign |= node->ownWalk;
				}
				if (foreign)
					continue;
				const auto before = shapes.find(shape);
				next[shape] = before != shapes.end() && before->second.hash == h ? before->second : Seen{ h, a_now };
			}
			shapes.swap(next);
		}
		/// Something was changed inside a frame, perhaps changed back.
		void Touch() { shapes.clear(); }
		/// Invariant 1, after the frame.
		void Hold(const Rig& a_rig, double a_now)
		{
			if (!a_rig.cache.ThisFrame().kept || restarts != a_rig.cache.restarts)
				keptSince = a_now, restarts = a_rig.cache.restarts;
			if (a_now - keptSince < 1.0)
				return;
			std::unordered_map<const Thing*, const Rec::Shape*> entries;
			for (const auto& entry : a_rig.cache.record.Shapes())
				if (entry.kind != Rec::Kind::kDead)
					entries[entry.object] = &entry;
			for (const auto& [shape, seen] : shapes) {
				if (a_now - seen.since < 1.0)
					continue;
				++checked;
				const auto entry = entries.find(shape);
				Check(entry != entries.end() && entry->second->kind == Rec::Kind::kStill && entry->second->reached, "invariant 1: a second without a change, and not in the kept map");
				Check(!a_rig.live.contains(shape), "invariant 1: a second without a change, and drawn");
			}
		}
	};
	std::map<const Rig*, Quiet> g_quiet;
	long long g_quietChecked = 0;

	void ClearMarks(World& a_world)
	{
		for (auto& thing : a_world.things)
			thing->mark = 0;
	}
	void CheckFrame(World& a_world, Rig& a_rig, const Light& a_light, std::uint32_t a_frame, double a_now, const char* a_what)
	{
		ClearMarks(a_world);
		std::vector<const Thing*> shapes;
		const Image want = FromScratch(a_world.root, a_light, &shapes);
		auto& quiet = g_quiet[&a_rig];
		if (a_frame <= 1)
			quiet = {};
		quiet.Look(shapes, a_now);
		const Image got = a_rig.Frame(a_world.root, a_light, a_frame, a_now);
		Check(got == want, a_what);
		quiet.Hold(a_rig, a_now);
		g_quietChecked += std::exchange(quiet.checked, 0);
		Check(a_rig.odd == 0, "F nothing is said to be drawn otherwise than recorded");
		std::set<const Thing*> marked(shapes.begin(), shapes.end());
		bool marks = true;
		for (auto& thing : a_world.things)
			marks &= (thing->mark != 0) == marked.contains(thing.get());
		Check(marks, "E marks equal the engine's");
		if (a_frame % 8 == 0) {
			const auto& nodes = a_rig.cache.record.Nodes();
			bool order = true;
			for (std::uint32_t i = 1; i < nodes.size(); ++i)
				order &= nodes[i].kind == Rec::Kind::kDead || nodes[i].parent < i;
			Check(order, "E parents come before their children");
		}
		g_written.clear();
	}
	Light AnyLight(int a_kind) { return { { 0.0f, 0.0f, -10.0f }, 130.0f, a_kind }; }

	void SingleChanges()
	{
		for (int kind = 0; kind < 3; ++kind)
			for (int what = 0; what < World::kChanges + 1; ++what)
				for (std::uint32_t seed = 0; seed < 12; ++seed) {
					World world(seed * 977 + 5);
					world.Build(60);
					Rig rig;
					const Light light = AnyLight(kind);
					std::uint32_t frame = 1;
					double now = 1.0;
					for (; frame < 70; ++frame, now += 0.02)
						CheckFrame(world, rig, light, frame, now, "A before the change");
					Check(rig.cache.Now() == Cache::State::kKept, "A the light has a kept map");
					if (what == World::kChanges) {
						auto* s = world.AnyShape();  // a mesh rewritten in place
						++g_meshVersion[s->mesh];
						g_written.insert(s->mesh);
					} else {
						world.Change(what);
						World::Bounds(world.root);
					}
					const std::string name = "A the frame of change " + std::to_string(what) + ", light kind " + std::to_string(kind);
					CheckFrame(world, rig, light, frame, now, name.c_str());
					for (int i = 0; i < 80; ++i)
						CheckFrame(world, rig, light, ++frame, now += 0.02, "A after the change");
				}
	}

	void RandomSequences()
	{
		Totals sum;
		for (std::uint32_t seed = 0; seed < 36; ++seed) {
			static constexpr double steps[] = { 0.02, 0.004, 0.0167, 0.033, 0.06 };  // seconds in a frame
			const double step = steps[seed % 5];
			World world(seed + 100);
			world.Build(seed % 4 == 0 ? 200 : 70);
			for (int i = seed % 4 == 1 ? 0 : 1 + world.I(8); i > 0; --i)
				world.AddHabit(world.I(World::kHabits));
			Rig rig;
			rig.probesOn = seed % 2 == 1;
			Light light = AnyLight(static_cast<int>(seed % 3));
			const int busy = seed % 5 == 0 ? 2 : 25;
			double now = 1.0;
			for (std::uint32_t frame = 1; frame < 2500; ++frame, now += step) {
				if (!world.habits.empty()) {
					world.Habits(frame);
					World::Bounds(world.root);
				}
				if (seed % 4 != 1 && world.I(300) == 0)
					world.AddHabit(world.I(World::kHabits));
				if (world.I(busy) == 0) {
					for (int n = 1 + world.I(4); n > 0; --n)
						world.Change(world.I(World::kChanges));
					if (world.I(8) == 0) {
						auto* s = world.AnyShape();
						++g_meshVersion[s->mesh];
						g_written.insert(s->mesh);
					}
					World::Bounds(world.root);
				}
				if (world.I(400) == 0)
					light.eye[world.I(3)] += world.F(-5, 5);
				if (world.I(900) == 0)
					light.radius = world.F(60, 140);
				g_turned = world.I(2) == 0;
				CheckFrame(world, rig, light, frame, now, "B a random frame");
			}
			Check(!rig.probeMismatch, "B the self-check agrees");
			const auto& t = rig.totals;
			sum.frames += t.frames, sum.keptFrames += t.keptFrames, sum.paintAll += t.paintAll, sum.parts += t.parts, sum.stillDraws += t.stillDraws, sum.liveDraws += t.liveDraws;
			sum.probes += t.probes, sum.probeRounds += t.probeRounds, sum.again += t.again;
		}
		Check(sum.keptFrames > sum.frames / 2 && sum.parts > 1000 && sum.probeRounds > 20, "B the interesting paths ran");
		Check(g_quietChecked > 1000000, "B invariant 1 had something to say");
		std::printf("B invariant 1 held for %lld shapes in all frames so far\n", g_quietChecked);
		std::printf("B %d frames, %d with a kept map, %d drawn whole, %d parts drawn again; draws of still / live objects %d / %d; %d probe rounds; %d walked twice\n", sum.frames, sum.keptFrames,
			sum.paintAll, sum.parts, sum.stillDraws, sum.liveDraws, sum.probeRounds, sum.again);
	}

	void Footprints()
	{
		std::mt19937 rng(9);
		const auto f = [&rng](float a, float b) { return std::uniform_real_distribution<float>(a, b)(rng); };
		std::int64_t points = 0, bounded = 0, area = 0;
		for (int round = 0; round < 300000; ++round) {
			Light light = AnyLight(round % 3);
			for (float& c : light.eye)
				c = f(-50, 50);
			const Map map = MakeMap(light);
			const Sphere sphere{ light.eye[0] + f(-90, 90), light.eye[1] + f(-90, 90), light.eye[2] + f(-90, 90), std::exp(f(-3.0f, 4.0f)) };
			const Footprint footprint = map.Of(sphere);
			bounded += !footprint.anywhere;
			for (int i = 0; i < footprint.count && !footprint.anywhere; ++i)
				area += footprint.rects[i].Area();
			for (int i = 0; i < 24; ++i) {
				float d[3] = { f(-1, 1), f(-1, 1), f(-1, 1) };
				const float length = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
				const float to = i < 16 || length > 1.0f ? 1.0f / std::max(length, 1e-3f) : 1.0f;  // mostly on the surface
				const float world[3] = { sphere.x + d[0] * to * sphere.r, sphere.y + d[1] * to * sphere.r, sphere.z + d[2] * to * sphere.r };
				for (std::uint32_t v = 0; v < map.count; ++v) {
					float x, y, depth;
					if (!Project(map.views[v], light.radius, world, x, y, depth))
						continue;
					++points;
					const int ix = std::min(static_cast<int>(x), kSize - 1), iy = std::min(static_cast<int>(y), kSize - 1);
					bool inside = footprint.anywhere;
					for (int r = 0; r < footprint.count; ++r)
						inside |= ix >= footprint.rects[r].x0 && ix < footprint.rects[r].x1 && iy >= footprint.rects[r].y0 && iy < footprint.rects[r].y1;
					Check(inside, "C a texel outside the footprint");
				}
			}
		}
		Check(bounded > 200000, "C most spheres are bounded");
		std::printf("C %lld texels inside their footprints; %.1f%% of the spheres bounded, mean %.1f%% of the map\n", static_cast<long long>(points),
			100.0 * static_cast<double>(bounded) / 300000.0, 100.0 * static_cast<double>(area) / static_cast<double>(bounded) / (kSize * kSize));
	}

	/// RootsOf by itself.
	void Starts()
	{
		Thing a, b, c;
		LightShadow::Roots<const Thing*> roots;
		roots.each = { &c };
		roots.again = 5;
		const auto is = [&](std::span<const Thing* const> a_list, const Thing* a_root, std::vector<const Thing*> a_each, const Thing* a_passedBy, std::uint32_t a_again) {
			RootsOf<const Thing*>(a_list, a_root, [](const Thing* a_thing) { return a_thing->hidden; }, roots);
			return roots.each == a_each && (roots.asleep ? roots.asked : nullptr) == a_passedBy && roots.again == a_again;
		};
		Check(is({}, &a, { &a }, nullptr, 0), "L without a list: the scene's root");
		Check(is({}, nullptr, {}, nullptr, 0), "L nothing at all");
		const std::vector<const Thing*> list{ &b, &a, &b, nullptr, &c, &a, &b };
		Check(is(list, &c, { &b, &a, &c }, nullptr, 3), "L each once, in the order they first come");
		a.hidden = c.hidden = true;
		Check(is(list, &c, { &b, &a, &c }, nullptr, 3), "L an entry that is hidden counts");
		Check(is({}, &a, {}, &a, 0), "L a hidden root does not");
		b.hidden = true;
		Check(is(list, &c, { &a, &b, &c }, &b, 2), "L nor does the first entry, but where it comes again");
		const std::vector<const Thing*> one{ &b };
		Check(is(one, &a, {}, &b, 0), "L then there may be none");
	}

	/// What another thread does between the comparison and the walk to the entry that is asked whether it is hidden; what a walk that comes to
	/// nothing, or a list whose first entry changes, does to a record.
	void FirstEntries()
	{
		for (int how = 0; how < 3; ++how) {
			World world(41);
			world.Build(60);
			Cell cell(world);
			cell.always.clear();
			if (how == 2)
				cell.seen.assign(cell.seen.size(), 0);
			Rig rig;
			rig.probesOn = true;  // what is not handed over because of it is explained
			const Light light = AnyLight(2);
			double now = 1.0;
			std::uint32_t frame = 1;
			const auto run = [&](int a_frames, const char* a_what) {
				for (int i = 0; i < a_frames; ++i) {
					cell.Write();
					if (how == 2)
						g_list = { cell.outside };  // one entry, and that is it
					CheckFrame(world, rig, light, frame++, now += 0.02, a_what);
				}
			};
			run(80, "L before");
			Check(rig.cache.ThisFrame().kept, "L a kept map before");
			const auto restarts = rig.cache.restarts;
			auto* const first = how == 2 ? cell.outside : world.rooms[0];
			for (int round = 0; round < 40; ++round) {
				if (how != 1) {  // hidden, or shown, while the light is walked
					cell.Write();
					if (how == 2)
						g_list = { cell.outside };
					rig.beforeWalk = [&] { first->hidden = !first->hidden; };
					rig.Frame(world.root, light, frame++, now += 0.02);
					rig.beforeWalk = nullptr;
					g_quiet[&rig].Touch();
					if (how == 2)
						first->hidden = false;
				} else {
					cell.seen[0] ^= 1;  // the first entry goes and comes
				}
				run(28 + round % 5, "L the first entry");
				Check(rig.cache.ThisFrame().kept, "L the first entry does not take the kept map away");
			}
			Check(rig.cache.restarts == restarts, "L nor the record");
		}
		World world(42);  // a walk that comes to nothing at all is not the one that was asked for
		world.Build(60);
		Rig rig;
		const Light light = AnyLight(2);
		std::uint32_t frame = 1;
		for (; frame < 80; ++frame)
			CheckFrame(world, rig, light, frame, 1.0 + frame * 0.02, "L before");
		g_nowhere = true;
		rig.Frame(world.root, light, frame, 1.0 + frame * 0.02);
		g_nowhere = false;
		Check(!rig.cache.ThisFrame().kept && rig.cache.Why() == Reason::kContradicted, "L a walk that comes to none of the roots is said");
	}

	/// A record does not grow by what goes and comes back. a_every: the frames between two changes.
	void NoGrowth()
	{
		const auto live = [](const Rec& a_record) {
			std::size_t nodes = 0, kids = 0;
			for (const auto& node : a_record.Nodes())
				if (node.kind != Rec::Kind::kDead)
					++nodes, kids += node.kidCount;
			return std::pair{ nodes, kids };
		};
		for (int how = 0; how < 3; ++how) {
			World world(44u + static_cast<std::uint32_t>(how));
			world.Build(150);
			Cell cell(world);
			cell.always.clear();
			Rig rig;
			const Light light = AnyLight(2);
			std::uint32_t frame = 1;
			const auto run = [&](int a_frames) {
				for (int i = 0; i < a_frames; ++i, ++frame) {
					World::Bounds(world.root);
					cell.Write();
					CheckFrame(world, rig, light, frame, 1.0 + frame * 0.02, "L a record that does not grow");
				}
			};
			run(80);
			const auto& record = rig.cache.record;
			std::size_t nodes = 0, space = 0;
			const auto [first, firstKids] = live(record);
			const auto restarts = rig.cache.restarts;
			for (int round = 0; round < 600; ++round) {
				cell.seen[static_cast<std::size_t>(round / 2 % 3)] ^= 1;  // one room after the other goes and comes back
				for (int n = 0; n < 3 && how == 1; ++n)  // and things go from one node to another
					cell.Change(7);
				if (how == 2) {  // and lists of children get longer and longer
					auto& kids = world.rooms[static_cast<std::size_t>(round % 3)]->kids;
					kids.insert(kids.end(), 20, nullptr);
				}
				run(2);
				if (round == 31)
					nodes = record.Nodes().size(), space = record.KidSpace();
			}
			Check(rig.cache.restarts == restarts && rig.cache.ThisFrame().kept, "L the record is the same one");
			if (how == 0) {
				Check(record.Nodes().size() == nodes && record.KidSpace() == space, "L rooms that go and come back take the places they had");
				Check(nodes <= first + 8, "L and no others");
			}
			// A list has room for a quarter more than it needs, and what longer ones had that were in its place; as much again may be given up.
			Check(record.Nodes().size() <= first * 2 && record.KidSpace() <= (std::max(firstKids, live(record).second) * 5 / 4 + 12 * first) * 2 + 4096, "L what goes to and fro makes a record no larger than it has to be");
			std::printf("L 300 times a room goes and comes back, %d: %zu nodes at first, %zu places in the end; %zu children, room for %zu\n", how, first, record.Nodes().size(), live(record).second, record.KidSpace());
		}
		World world(47);  // for a long time, in every frame
		world.Build(60);
		Cell cell(world);
		cell.always.clear();
		Rig rig;
		const Light light = AnyLight(2);
		bool large = false;
		for (std::uint32_t frame = 1; frame < 15000; ++frame) {
			cell.seen[0] = frame % 2, cell.seen[2] = !cell.seen[0];
			cell.Write();
			rig.Frame(world.root, light, frame, 1.0 + frame * 0.02);
			large |= rig.cache.Why() == Reason::kTooLarge;
		}
		Check(!large && rig.cache.ThisFrame().kept, "L rooms that trade places in every frame do not make a record too large");
	}

	/// Much is moved together only in a frame in which the light's map is drawn as a whole anyway.
	void MuchToMove()
	{
		World world(48);
		world.Build(150);
		Rig rig;
		Light light = AnyLight(2);
		std::uint32_t frame = 1;
		const auto run = [&](int a_frames) {
			for (int i = 0; i < a_frames; ++i, ++frame) {
				World::Bounds(world.root);
				CheckFrame(world, rig, light, frame, 1.0 + frame * 0.02, "L long lists of children");
			}
		};
		run(80);
		const auto& record = rig.cache.record;
		const auto restarts = rig.cache.restarts;
		std::size_t before = 0;
		for (std::size_t length = 1000; length < 27000; length = length * 13 / 10) {
			for (auto* room : world.rooms)
				room->kids.resize(std::max(room->kids.size(), length), nullptr);
			const int whole = rig.totals.paintAll;
			run(1);
			if (length > 22000)
				Check(rig.totals.paintAll == whole && record.KidSpace() >= before, "L in a frame like any other they stay where they are");
			before = record.KidSpace();
		}
		run(80);
		Check(record.KidSpace() == before && before > 200000, "L and go on staying there");
		const int whole = rig.totals.paintAll;
		for (auto* ref : world.refs)
			World::Move(ref, 3.0f, 0.0f, 0.0f);
		run(1);
		Check(rig.totals.paintAll == whole + 1 && record.KidSpace() < before / 2 && rig.cache.restarts == restarts, "L until all of the map is drawn again");
		std::printf("L long lists: room for %zu, then %zu\n", before, record.KidSpace());
		run(80);
		// What one record has given up says nothing about the next.
		const auto longer = [&] {
			for (auto* room : world.rooms)
				room->kids.resize(room->kids.size() * 13 / 10, nullptr);
			run(1);
		};
		longer();
		for (auto* room : world.rooms)
			room->kids.resize(12000);
		light.eye[0] += 1.0f;
		run(80);
		const std::size_t fresh = record.KidSpace();
		Check(rig.cache.restarts == restarts + 1 && rig.cache.ThisFrame().kept, "L another record");
		longer();
		longer();
		before = record.KidSpace();
		for (auto* ref : world.refs)
			World::Move(ref, -3.0f, 0.0f, 0.0f);
		run(1);
		Check(before > fresh * 2 && record.KidSpace() < before && record.KidSpace() > fresh, "L is moved together by what it has given up itself");
		run(80);
	}

	/// A shape that is a root below another root: drawn in every frame, and its entry stays the same one.
	void NestedStays()
	{
		World world(43);
		world.Build(60);
		Cell cell(world);
		cell.always.clear();
		Thing* shape = nullptr;
		for (auto* s : world.shapes)
			if (!s->skinned && !shape)
				for (const Thing* above = s->parent; above; above = above->parent)
					if (above == world.rooms[1])
						shape = s;
		shape->hidden = false;
		cell.always.push_back({ shape, shape->serial });
		Rig rig;
		const Light light = AnyLight(2);
		std::uint32_t frame = 1, entry = 0;
		int others = 0;
		for (; frame < 300; ++frame) {
			cell.Write();
			CheckFrame(world, rig, light, frame, 1.0 + frame * 0.02, "L a nested shape");
			const auto& shapes = rig.cache.record.Shapes();
			std::uint32_t here = UINT32_MAX;
			for (std::uint32_t i = 0; i < shapes.size(); ++i)
				if (shapes[i].kind != Rec::Kind::kDead && shapes[i].object == shape && shapes[i].always == kNested)
					here = i;
			if (frame > 80) {
				Check(here != UINT32_MAX && shapes[here].kind == Rec::Kind::kLive, "L it is nested in every frame");
				others += here != entry;
				Check(rig.cache.record.Nodes()[0].known, "L and nothing is looked for because of it");
			}
			entry = here;
		}
		Check(others <= 1, "L its entry is not made anew");
	}

	/// Cells with rooms: whatever happens to the engine's list.
	void Rooms()
	{
		Totals sum;
		long long again = 0, nested = 0, changes = 0, restarts = 0;
		for (std::uint32_t seed = 0; seed < 30; ++seed) {
			World world(seed + 2100);
			world.Build(60);
			Cell cell(world);
			for (int i = seed % 3 ? 1 + world.I(5) : 0; i > 0; --i)
				world.AddHabit(world.I(World::kHabits));
			Rig rig;
			rig.probesOn = seed % 2 == 1;
			const Light light = AnyLight(static_cast<int>(seed % 3));
			double now = 1.0;
			cell.twice = true;  // a light that has just come
			for (std::uint32_t frame = 1; frame < 2000; ++frame, now += 0.02) {
				if (!world.habits.empty())
					world.Habits(frame);
				if (world.I(seed % 5 ? 30 : 4) == 0)
					world.Change(world.I(World::kChanges));
				if (world.I(seed % 4 ? 25 : 3) == 0) {
					const int what = world.I(Cell::kChanges);
					if (what != 3 || cell.none || world.I(12) == 0)
						cell.Change(what), ++changes;
				}
				World::Bounds(world.root);
				cell.Write();
				g_turned = world.I(2) == 0;
				CheckFrame(world, rig, light, frame, now, "L a cell with rooms");
				again += rig.again;
				nested += rig.cache.record.NestedRoots();
			}
			Check(!rig.probeMismatch, "L the self-check agrees");
			const auto& t = rig.totals;
			sum.frames += t.frames, sum.keptFrames += t.keptFrames, sum.paintAll += t.paintAll, sum.parts += t.parts, sum.probeRounds += t.probeRounds;
			restarts += rig.cache.restarts;
		}
		Check(sum.keptFrames > sum.frames * 4 / 5, "L the lights have their kept maps");
		Check(again > 30000 && nested > 30000 && changes > 3000 && sum.parts > 1000 && sum.probeRounds > 10, "L the interesting paths ran");
		std::printf("L %d frames, %d with a kept map; %lld entries that came again, %lld nested, %lld changes of the list; %d drawn whole, %d parts drawn again, %lld records\n", sum.frames, sum.keptFrames,
			again, nested, changes, sum.paintAll, sum.parts, restarts);
	}

	/// The same cell with nothing going on: as little is drawn as without rooms.
	void RoomsAtRest()
	{
		World world(31);
		world.Build(80);
		Cell cell(world);
		for (auto* s : world.shapes)
			s->skinned = false;
		for (auto& thing : world.things)
			thing->ownWalk = false;
		cell.always.clear();
		cell.Write();
		World::Bounds(world.root);
		Rig rig;
		const Light light = AnyLight(2);
		double now = 1.0;
		std::uint32_t frame = 1;
		for (; frame < 75; ++frame, now += 0.02)
			CheckFrame(world, rig, light, frame, now, "L settling");
		const Totals before = rig.totals;
		for (int i = 0; i < 300; ++i) {
			cell.backwards = i % 3 == 0;  // another order, entries twice: nothing to do
			cell.twice = i % 5 == 0;
			cell.Write();
			CheckFrame(world, rig, light, ++frame, now += 0.02, "L at rest");
		}
		Check(rig.totals.keptFrames == before.keptFrames + 300 && rig.again > 0, "L at rest the kept map is in use");
		Check(rig.totals.stillDraws == before.stillDraws && rig.totals.liveDraws == before.liveDraws && rig.totals.paintAll == 1, "L at rest nothing is drawn");
		// A door closes and opens: the record stays.
		const auto restarts = rig.cache.restarts;
		for (int i = 0; i < 400; ++i) {
			cell.seen[1] = i / 100 % 2 == 1;
			cell.Write();
			CheckFrame(world, rig, light, ++frame, now += 0.02, "L a door");
			Check(rig.cache.ThisFrame().kept, "L a door does not take the kept map away");
		}
		Check(rig.cache.restarts == restarts, "L nor the record");
		// A hidden entry is walked unless it is the first one. Hidden rooms trade that place: what comes into it goes from the map, what leaves it
		// comes back, in the same frame and with nothing changed about either.
		const auto reached = [&](const Thing* a_room) {
			std::vector<const Thing*> shapes;
			FromScratch(world.root, light, &shapes);
			return std::any_of(shapes.begin(), shapes.end(), [&](const Thing* s) { while (s && s != a_room) s = s->parent; return s != nullptr; });
		};
		cell.seen.assign(cell.seen.size(), 1);
		cell.backwards = false;
		world.rooms[0]->hidden = world.rooms[2]->hidden = true;
		for (int i = 0; i < 300; ++i) {
			cell.backwards = i / 40 % 2 == 1;
			cell.twice = i % 100 == 70;  // written twice: the first one comes again
			cell.Write();
			if (i % 40 == 20 && i % 100 != 70)
				Check(!reached(world.rooms[cell.backwards ? 2 : 0]) && reached(world.rooms[cell.backwards ? 0 : 2]), "L the first entry is not walked if it is hidden, another one is");
			CheckFrame(world, rig, light, ++frame, now += 0.02, "L hidden rooms");
		}
		Check(rig.cache.ThisFrame().kept, "L hidden rooms do not take the kept map away");
		world.root->hidden = true;  // and without a list the root is asked, too
		cell.none = true;
		cell.Write();
		for (int i = 0; i < 80; ++i)
			CheckFrame(world, rig, light, ++frame, now += 0.02, "L a hidden root");
		world.root->hidden = false;
		for (int i = 0; i < 80; ++i)
			CheckFrame(world, rig, light, ++frame, now += 0.02, "L the root is shown");
		cell.none = false;
		// Another cell, all at once.
		World other(32);
		other.Build(50);
		Cell second(other);
		const auto was = rig.cache.restarts;
		CheckFrame(other, rig, light, ++frame, now += 0.02, "L another cell");
		Check(rig.cache.restarts == was + 1 && rig.cache.Why() == Reason::kSceneChanges && !rig.cache.ThisFrame().kept, "L another cell is another scene");
		for (int i = 0; i < 80; ++i)
			CheckFrame(other, rig, light, ++frame, now += 0.02, "L in the other cell");
		Check(rig.cache.ThisFrame().kept, "L and there is a kept map there");
	}

	void AtRest()
	{
		World world(3);
		world.Build(120);
		for (auto* s : world.shapes)
			s->skinned = false;
		for (auto& thing : world.things)
			thing->ownWalk = false;
		World::Bounds(world.root);
		Rig rig;
		const Light light = AnyLight(0);
		double now = 1.0;
		std::uint32_t frame = 1;
		for (; frame < 100; ++frame, now += 0.02)
			CheckFrame(world, rig, light, frame, now, "D settling");
		const Totals before = rig.totals;
		for (int i = 0; i < 1000; ++i)
			CheckFrame(world, rig, light, ++frame, now += 0.02, "D at rest");
		Check(rig.totals.stillDraws == before.stillDraws && rig.totals.liveDraws == before.liveDraws && rig.totals.paintAll == 1, "D at rest nothing is drawn");
		Check(before.paintAll == 1, "D the kept map is drawn once");
		// Something that moves for a second and rests for two, 200 times. A second after every stop it is in the kept map again.
		Thing* mover = const_cast<Thing*>(world.rooms[0]->kids[0]);
		mover->hidden = false;
		World::Bounds(world.root);
		const auto again = [&rig] { return rig.totals.parts + rig.totals.paintAll; };
		int parts = again(), late = 0;
		const int still = rig.totals.stillDraws;
		for (int i = 0; i < 30000; ++i) {
			if (i % 150 < 50) {
				World::Move(mover, i % 300 < 150 ? 0.05f : -0.05f, 0.0f, 0.0f);
				World::Bounds(world.root);
			}
			const Totals was = rig.totals;
			CheckFrame(world, rig, light, ++frame, now += 0.02, "D a mover");
			late += i % 150 >= 100 && (rig.totals.liveDraws != was.liveDraws || rig.totals.stillDraws != was.stillDraws);
		}
		parts = again() - parts;
		Check(late == 0, "D a second after it stops nothing is drawn");
		Check(parts <= 200, "D while it moves it is not in the kept map");
		// Something that moves every other frame does not go back and forth.
		const int partsBefore = again();
		for (int i = 0; i < 1000; ++i) {
			if (i % 2) {
				World::Move(mover, i % 4 == 1 ? 0.5f : -0.5f, 0.0f, 0.0f);
				World::Bounds(world.root);
			}
			CheckFrame(world, rig, light, ++frame, now += 0.02, "D a trembling thing");
		}
		Check(again() - partsBefore <= 1, "D what trembles stays out of the kept map");
		std::printf("D 200 stops and starts: %d parts drawn again, %d still draws, %d frames with draws more than a second after a stop\n", parts, rig.totals.stillDraws - still, late);
	}

	/// Another thread changes the scene inside a frame; it may change it back before the next one.
	void Races()
	{
		int races = 0, wrongInside = 0;
		for (std::uint32_t seed = 0; seed < 40; ++seed) {
			World world(seed + 500);
			world.Build(80);
			std::optional<Cell> cell;
			if (seed >= 30)
				cell.emplace(world);
			Rig rig;
			rig.probesOn = seed % 2 == 1;
			const Light light = AnyLight(static_cast<int>(seed % 3));
			double now = 1.0;
			std::uint32_t frame = 1;
			for (; frame < 1500; ++frame, now += 0.02) {
				if (world.I(6) == 0) {  // so that something is drawn again
					world.Change(world.I(18));
					World::Bounds(world.root);
				}
				if (cell)
					cell->Write();
				if (world.I(4) != 0) {
					CheckFrame(world, rig, light, frame, now, "I a frame without a race, whatever the last one was");
					continue;
				}
				++races;
				std::vector<std::pair<Thing*, Thing>> before;
				const auto change = [&] {
					for (int n = 1 + world.I(3); n > 0; --n) {
						auto* thing = world.I(3) ? world.AnyShape() : world.AnyRef(true);
						if (!thing || std::any_of(before.begin(), before.end(), [thing](const auto& b) { return b.first == thing; }))
							continue;  // twice in one walk could be there and back again, which nobody can tell
						before.emplace_back(thing, *thing);
						switch (world.I(6)) {
						case 0: thing->material = thing->material < 1.0f ? 1.0f : 0.5f; break;
						case 1: thing->fade = thing->fade > 0.0f ? 0.0f : 1.0f; break;
						case 2: thing->lod ^= 1; break;
						case 3: if (thing->shape) thing->bound.x += world.F(-50, 50); break;
						case 4: if (!thing->shape) thing->active = thing->active < 0 ? 0 : -1; break;
						case 5: thing->uv = world.F(0, 1); break;
						}
					}
				};
				const auto back = [&] {
					for (auto it = before.rbegin(); it != before.rend(); ++it)
						*it->first = it->second;
				};
				const int when = world.I(4);
				if (when == 0)
					rig.beforeDraws = change;
				else if (when == 1)
					rig.beforeWalk = change;
				else if (when == 2)
					rig.beforeWalk = change, rig.beforeDraws = back;  // there and back while the engine made up its mind
				else
					g_inWalk = [&](const Thing*) {
						if (world.I(40) == 0)
							change();
					};
				ClearMarks(world);
				const Image got = rig.Frame(world.root, light, frame, now);
				rig.beforeWalk = rig.beforeDraws = nullptr;
				g_inWalk = nullptr;
				wrongInside += got != FromScratch(world.root, light);
				g_written.clear();
				g_quiet[&rig].Touch();
				if (when == 2)
					rig.odd = 0;  // nobody can tell any more that there was a change
				Check(rig.odd == 0, "I a change by another thread is not said to be anything else");
				if (when == 3 || world.I(2))  // back again, before anybody has compared
					back();
				World::Bounds(world.root);
			}
			Check(!rig.probeMismatch, "I a change by another thread is not a failed self-check");
		}
		// The same while the light is recorded and its kept map is drawn whole: what fails to come then is not lost.
		for (std::uint32_t seed = 0; seed < 60; ++seed) {
			World world(seed + 700);
			world.Build(60);
			Rig rig;
			const Light light = AnyLight(static_cast<int>(seed % 3));
			double now = 1.0;
			for (std::uint32_t frame = 1; frame < 120; ++frame, now += 0.02) {
				std::vector<std::pair<Thing*, float>> before;
				if (!rig.totals.keptFrames && seed % 2)
					g_inWalk = [&](const Thing* a_thing) {  // the walk is at it, and has not looked at its fade yet
						if (rig.cache.ThisFrame().walk != Cache::Walk::kPlain && !a_thing->shape && a_thing != world.root && world.I(3) == 0)
							before.emplace_back(const_cast<Thing*>(a_thing), std::exchange(const_cast<Thing*>(a_thing)->fade, 0.0f));
					};
				else if (!rig.totals.keptFrames)
					rig.beforeWalk = [&] {
						if (rig.cache.ThisFrame().walk == Cache::Walk::kPlain)
							return;
						for (auto* ref : world.refs)
							if (world.I(3) == 0)
								before.emplace_back(ref, std::exchange(ref->fade, 0.0f));
					};
				if (frame < 110 && (rig.beforeWalk || g_inWalk || rig.totals.keptFrames < 3)) {
					rig.Frame(world.root, light, frame, now);
					g_quiet[&rig] = {};
					g_quiet[&rig].keptSince = now;
				} else {
					CheckFrame(world, rig, light, frame, now, "I after races at the beginning");
				}
				rig.beforeWalk = nullptr;
				g_inWalk = nullptr;
				for (auto it = before.rbegin(); it != before.rend(); ++it)
					it->first->fade = it->second;
			}
		}
		Check(races > 5000 && wrongInside > 100, "I there were races that showed");
		std::printf("I %d frames with a change inside, %d of them not as if drawn after it; the frames after them: all right\n", races, wrongInside);
	}

	/// Another thread attaches something to a node while the walk is in it: that one frame does not make the node's other children live.
	void LateGuests()
	{

		for (std::uint32_t seed = 0; seed < 24; ++seed) {
			World world(seed + 900);
			world.Build(60);
			Rig rig;
			const Light light = AnyLight(static_cast<int>(seed % 3));
			double now = 1.0;
			std::uint32_t frame = 1;
			for (int round = 0; round < 12; ++round) {
				for (int i = 0; i < 70; ++i, now += 0.02)
					CheckFrame(world, rig, light, frame++, now, "I before and after a late guest");
				bool come = false;
				g_inWalk = [&](const Thing* a_thing) {
					if (std::exchange(come, true) || !a_thing->shape)
						return;
					auto* const at = world.I(2) ? const_cast<Thing*>(a_thing)->parent : world.rooms[world.I(3)];
					if (at && !at->ownWalk)
						World::Attach(at, world.NewShape(world.F(-30, 30), world.F(-30, 30), 40.0f));
					World::Bounds(world.root);
				};
				g_inWalk = [&, inner = g_inWalk](const Thing* a_thing) { if (a_thing->shape && !come) inner(a_thing); };
				rig.Frame(world.root, light, frame++, now += 0.02);
				g_inWalk = nullptr;
				now += 0.02;
			}

			Check(rig.totals.keptFrames > 700, "I a late guest does not take the kept map away");
		}
	}

	/// What the random sequences found once, by itself: each of these was wrong at some time.
	void FoundBefore()
	{
		for (int kind = 0; kind < 3; ++kind)
			for (const double step : { 0.02, 0.06 })
				for (int what = 0; what < 16; ++what) {
					World world(static_cast<std::uint32_t>(kind + 10 * what));
					world.Build(12);
					auto* room = world.rooms[0];
					auto* node = world.New(false);
					World::Attach(room, node);
					Thing* shapes[3];
					for (int i = 0; i < 3; ++i) {
						shapes[i] = world.NewShape(static_cast<float>(i * 12 - 12), 0.0f, 30.0f);
						shapes[i]->skinned = false, shapes[i]->casts = true, shapes[i]->hidden = what == 1 && i;
						World::Attach(node, shapes[i]);
					}
					shapes[0]->skinned = what == 1 || what == 2;
					node->active = what == 0 ? 1 : what == 5 || what == 10 ? 0 : -1;
					auto* inner = world.New(false);
					World::Attach(node, inner);
					inner->hidden = what == 1;
					World::Attach(inner, world.NewShape(0.0f, 10.0f, 30.0f));
					auto* stranger = world.NewShape(5.0f, -10.0f, 35.0f);  // hangs nowhere
					auto* other = world.New(false);
					if (what == 10 || what == 12) {
						World::Attach(world.rooms[1], other);
						for (int i = 0; i < 2; ++i) {  // one over the other
							auto* shape = world.NewShape(55.0f, 0.0f, 60.0f);
							shape->skinned = false, shape->casts = true;
							World::Attach(i ? other : world.rooms[1], shape);
						}
					}
					if (what == 11 || what == 14)
						shapes[0]->material = 0.5f;
					node->turns = g_turned = what == 15;  // always walked from the last child to the first
					if (what == 12)
						shapes[0]->skinned = true;  // so that the walk always comes to the node
					int met = 0;
					bool look = false;
					World::Bounds(world.root);
					Rig rig;
					rig.probesOn = true;
					const Light light = AnyLight(kind);
					double now = 1.0;
					for (std::uint32_t frame = 1; frame < 400; ++frame, now += step) {
						if (what == 0 && frame % 60 == 0)
							std::rotate(node->kids.begin(), node->kids.begin() + 1, node->kids.end());  // a switch node's place now holds another child
						if (what == 1 && frame % 40 == 0)
							shapes[0]->hidden = !shapes[0]->hidden;  // the only child, and never still
						if (what == 2 && frame == 200)
							shapes[0]->skinned = false;  // it may be still from now on
						if (what == 3 && frame % 40 == 0)
							room->fade = room->fade > 0.0f ? 0.0f : 1.0f;  // the walk comes back to nodes it has not been at for a while
						if (what == 4) {
							room->swell = static_cast<float>(frame % 7);  // the room's bound never rests, and one below it leaves the light and returns
							if (frame % 50 == 0)
								World::Move(node, frame % 100 ? 900.0f : -900.0f, 0.0f, 0.0f);
						}
						const bool turn = (what == 7 || what == 9) && frame % 45 == 0;
						if (turn)  // the bound alone goes and comes back, and with it all below
							node->away = node->away == 0.0f ? 9000.0f : 0.0f;
						if ((what == 10 || what == 12) && frame % 40 == 0)
							other->away = other->away == 0.0f ? 9000.0f : 0.0f;
						if ((what == 11 || what == 13 || what == 14) && frame % 45 == 0)
							shapes[0]->uv += 0.125f;
						if (what == 8) {  // for a moment the walk hands over what is not among the children
							node->ownWalk = frame >= 100 && frame < 103, node->known = false;
							node->effects = { shapes[0], shapes[1], shapes[2], inner, stranger };
							node->kindFlags = frame == 100;  // so that the walk comes to it
						}
						World::Bounds(world.root);
						if (what == 7 || what >= 9)
							room->bound = world.rooms[1]->bound = world.root->bound = { 0.0f, 0.0f, 0.0f, 1000.0f };
						const auto race = [&] {  // whatever the frame itself looks like, the next one is right
							rig.Frame(world.root, light, frame, now);
							rig.beforeWalk = rig.betweenWalks = rig.beforeDraws = rig.afterDraws = nullptr;
							g_quiet[&rig].Touch();
						};
						if (what == 9 && turn && node->away == 0.0f) {  // it is back, and faded for the length of the one walk that looks at it
							rig.beforeWalk = [&] { node->fade = 0.0f; };
							rig.beforeDraws = [&] { node->fade = 1.0f; };
							race();
							rig.odd = 0;
							++met;
							continue;
						}
						if (what == 10 && frame > 100 && frame % 40 == 0) {  // a switch node's place changes between the first walk and the second
							rig.betweenWalks = [&] { node->active = 1, ++met; };
							race();
							node->active = 0;
							Check(rig.odd == 0, "F a change between two walks explains what the second one found");
							continue;
						}
						if (what == 12 && frame > 100 && frame % 40 == 0) {  // passed by in the first walk, gone into in the second, and changed there
							rig.beforeWalk = [&] { node->fade = 0.0f; };
							rig.betweenWalks = [&] { node->fade = 1.0f, shapes[1]->uv += 0.125f, ++met; };
							rig.beforeDraws = [&] { node->fade = 1.0f; };
							race();
							rig.odd = 0;
							continue;
						}
						const auto tried = [&](int a_tries) {  // it is being tried in the kept map in this frame
							for (const auto& entry : rig.cache.record.Shapes())
								if (entry.object == shapes[0] && entry.kind == Rec::Kind::kLive && entry.attempt && entry.tries == a_tries)
									return true;
							return false;
						};
						if (what == 13)  // it moves away right after it has been drawn into the kept map: the next frame says whether anything stays
							rig.afterDraws = [&] {
								if (rig.cache.ThisFrame().kept && frame > 60 && tried(0))
									World::Move(shapes[0], ++met % 2 ? 25.0f : -25.0f, 0.0f, 0.0f);
							};
						if (what == 14 && frame > 60 && !std::exchange(look, false)) {  // not come to in the third of its tries, and nothing to see of that when the walk is over
							bool gone = false;
							g_inWalk = [&](const Thing* a_thing) {
								if (a_thing == world.root && tried(2))
									node->active = 1, gone = true;
								if (a_thing == world.rooms[1])
									node->active = -1;
							};
							rig.Frame(world.root, light, frame, now);
							g_inWalk = nullptr;
							rig.odd = 0;
							g_quiet[&rig].Touch();
							look = gone;  // the next frame says what was made of it
							met += gone;
							continue;
						}
						if (what == 11) {  // it casts nothing, but for the moment in which it is tried for the third time
							rig.beforeWalk = [&] {
								if (tried(2))
									shapes[0]->material = 1.0f, ++met;
							};
							rig.beforeDraws = [&] { shapes[0]->material = 0.5f; };
							rig.Frame(world.root, light, frame, now);
							rig.beforeWalk = rig.beforeDraws = nullptr;
							Check(rig.odd == 0, "F drawn once by accident is not taken for what it does");
							continue;
						}
						if (what == 5 && frame > 100 && frame % 5 == 0) {  // a switch node's place, changed for the length of a walk
							rig.beforeWalk = [&] { node->active = 1; };
							rig.beforeDraws = [&] { node->active = 0; };
							rig.Frame(world.root, light, frame, now);
							rig.beforeWalk = rig.beforeDraws = nullptr;
							rig.odd = 0;
							g_quiet[&rig].Touch();
							continue;
						}
						if (what == 6 && frame > 60 && frame % 4 == 0) {  // the walk comes to something that has changed, and is not at the draws
							node->kindFlags ^= 1;
							rig.beforeWalk = [&] { shapes[0]->material = 0.5f; };
							rig.beforeDraws = [&] { shapes[0]->material = 1.0f; };
							rig.Frame(world.root, light, frame, now);
							rig.beforeWalk = rig.beforeDraws = nullptr;
							Check(rig.odd == 0, "F a change the walk has seen explains what was not drawn");
							g_quiet[&rig].Touch();
							continue;
						}
						CheckFrame(world, rig, light, frame, now, ("F what was wrong before, " + std::to_string(what)).c_str());
					}
					g_turned = false;
					Check(what < 9 || what == 15 || met > 2, ("F it came to that, " + std::to_string(what) + ": " + std::to_string(met)).c_str());
				}
	}

	void OwnWalks()
	{
		for (const bool known : { true, false })
			for (int later = 0; later < 2; ++later) {
				World world(77);
				world.Build(60);
				Thing* decals = later ? nullptr : world.AddDecal(known);
				World::Bounds(world.root);
				Rig rig;
				const Light light = AnyLight(2);
				double now = 1.0;
				std::uint32_t frame = 1;
				for (; frame < 3000; ++frame, now += 0.02) {
					if (later && frame == 500)
						decals = world.AddDecal(known);
					if (frame > 1000 && frame % 200 == 0) {  // one more mark, hanging as the first
						auto* shape = world.NewShape(world.F(-40, 40), world.F(-40, 40), 40.0f);
						shape->skinned = false;
						World::Attach(const_cast<Thing*>(decals->kids[0]), shape);
						decals->effects.push_back(shape);
					}
					if (decals)
						World::Bounds(world.root);
					CheckFrame(world, rig, light, frame, now, "J a frame with decals");
				}
				Check(rig.totals.keptFrames > 2950 && rig.totals.again == 0, "J the light keeps its map");
				Check(rig.totals.parts == 0 && rig.totals.paintAll == 1, "J and nothing of a decal gets into it");
				Image casts(kSize * kSize, 0xFFFF);
				for (std::uint32_t v = 0; v < 2; ++v)
					DrawShape(*decals->effects[0], light, MakeMap(light), casts);
				Check(casts != Image(kSize * kSize, 0xFFFF), "J the decal can be seen");
				std::printf("J decals, %s, %s: %d of %d frames with a kept map, walked twice %d times\n", known ? "named by the scene" : "found out by the walk",
					later ? "later" : "from the start", rig.totals.keptFrames, rig.totals.frames, rig.totals.again);
			}
	}

	void Reasons()
	{
		World world(5);
		world.Build(40);
		Rig rig;
		Light light = AnyLight(0);
		std::uint32_t frame = 0;
		double now = 1.0;
		const auto step = [&] { rig.Frame(world.root, light, ++frame, now += 0.02); };
		const auto until = [&](Reason a_why, const char* a_what) {
			step();
			Check(!rig.cache.ThisFrame().kept && rig.cache.Why() == a_why, a_what);
			for (int i = 0; i < 20; ++i, step())
				Check(rig.cache.Why() == a_why, a_what);
			for (int i = 0; i < 60; ++i, step())
				if (rig.cache.ThisFrame().kept)
					return;
			Check(false, "K the light gets its kept map");
		};
		until(Reason::kNewLight, "K a new light");
		light.eye[0] += 1.0f;
		until(Reason::kViewChanges, "K the light moved");
		++rig.rooms;
		until(Reason::kRoomsChange, "K a door opened");
		auto* root = world.New(false);
		root->kids = world.root->kids, root->bound = world.root->bound;
		world.root = root;
		until(Reason::kSceneChanges, "K another scene");
		rig.cache.Restart(now, frame, Reason::kNotDrawn);
		until(Reason::kNotDrawn, "K the caller's reason");
		rig.cache.Restart(now, frame, Reason::kNewLight);
		rig.mayBegin = false;
		for (int i = 0; i < 100; ++i)
			step();
		Check(rig.cache.Why() == Reason::kWaitsTurn && rig.cache.Now() == Cache::State::kPlain, "K waits to be recorded");
		rig.mayBegin = true;
		step();
		Check(rig.cache.Why() == Reason::kWatching && rig.cache.Begins(), "K recorded");
		rig.mayBegin = false;
		for (int i = 0; i < 100; ++i)
			step();
		Check(rig.cache.Why() == Reason::kWaitsTurn && rig.cache.Now() == Cache::State::kWatching, "K waits for its kept map");
		rig.mayBegin = true;
		step();
		Check(rig.cache.ThisFrame().kept && rig.cache.Begins(), "K its kept map is drawn");
	}

	/// MakeView takes what a footprint can be worked out from, and nothing else.
	void Views()
	{
		float viewProj[4][4] = { { 0.0f, 0.5f, 0.0f, 0.0f }, { -0.5f, 0.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 0.5f, 0.0f }, { 3.0f, 4.0f, 5.0f, 1.0f } };  // turned, scaled, moved
		const float eye[3] = { 1, 2, 3 }, viewport[4] = { 0, 32, 64, 32 };
		View view;
		Check(MakeView(viewProj, eye, viewport, -1.0f, view) && view.side == -1.0f && view.kind == View::Kind::kParaboloid, "H a rigid view");
		Check(view.matrix[0][1] == -1.0f && view.matrix[1][0] == 1.0f && view.matrix[2][2] == 1.0f && view.matrix[0][3] == 6.0f, "H its scale is taken out");
		Check(view.viewport[1] == 32.0f && view.eye[2] == 3.0f, "H viewport and eye");
		viewProj[3][3] = 2.0f;
		Check(!MakeView(viewProj, eye, viewport, 1.0f, view) && view.viewport[3] == 32.0f, "H w is not 1");
		viewProj[3][3] = 1.0f, viewProj[0][1] = 0.6f;
		Check(!MakeView(viewProj, eye, viewport, 1.0f, view), "H scaled unevenly");
		viewProj[0][1] = 0.5f, viewProj[0][0] = 0.3f, viewProj[1][0] = -0.4f;
		Check(!MakeView(viewProj, eye, viewport, 1.0f, view), "H skewed");
		Check(MakeView(viewProj, eye, viewport, 0.0f, view) && view.kind == View::Kind::kPerspective && view.matrix[1][0] == 0.5f && view.matrix[0][3] == 3.0f, "H any perspective view");
	}

	/// The same objects through another view: footprints follow it.
	void NewView()
	{
		World world(8);
		world.Build(80);
		Rig rig;
		const Light light = AnyLight(0);
		for (std::uint32_t frame = 1; frame < 100; ++frame)
			CheckFrame(world, rig, light, frame, frame * 0.02, "H before");
		const Rect all{ 0, 0, kSize, kSize };
		auto& cache = rig.cache;
		cache.record.ForEachIn(all, cache.Views(), cache.ViewsSerial(), [](std::uint32_t) {});
		Map other = cache.Views();
		other.views[0].viewport[2] = other.views[0].viewport[3] = kSize / 2.0f;
		cache.SetMap(other);
		cache.record.ForEachIn(all, cache.Views(), cache.ViewsSerial(), [&](std::uint32_t a_index) {
			const auto& shape = cache.record.Shapes()[a_index];
			const Footprint want = other.Of(Model::Space(shape.state));
			bool same = want.count == shape.footprint.count && want.anywhere == shape.footprint.anywhere;
			for (int i = 0; i < want.count && same; ++i)
				same = std::memcmp(&want.rects[i], &shape.footprint.rects[i], sizeof(Rect)) == 0;
			Check(same, "H footprints are those of the view in use");
		});
		int unknown = 0;
		for (const auto& shape : cache.record.Shapes())
			if (shape.footprintOf && !shape.footprint.anywhere)
				*shape.state.measured = false;  // nobody knows any more how large they are
		cache.record.ForEachIn(all, cache.Views(), cache.ViewsSerial(), [&](std::uint32_t a_index) {
			unknown += cache.record.Shapes()[a_index].footprint.anywhere;
			Check(cache.record.Shapes()[a_index].footprint.anywhere, "H a footprint follows what is known of the size");
		});
		Check(unknown > 5, "H there were such");
		// A plan does not outlive its record.
		cache.Restart(3.0, 100, Reason::kOff);
		Check(!cache.ThisFrame().kept && !cache.ThisFrame().paintAll && cache.ThisFrame().clear.empty() && cache.ThisFrame().walk == Cache::Walk::kPlain, "H no plan without a record");
	}

	void ProbesFindErrors()
	{
		int found = 0;
		for (std::uint32_t seed = 0; seed < 20; ++seed) {
			World world(seed + 40);
			world.Build(60);
			Rig rig;
			rig.probesOn = true;
			const Light light = AnyLight(0);
			double now = 1.0;
			std::uint32_t frame = 1;
			for (; frame < 100; ++frame, now += 0.02)
				CheckFrame(world, rig, light, frame, now, "F before");
			Check(!rig.probeMismatch, "F no false alarm");
			// A rewrite nobody reports.
			std::vector<const Thing*> shapes;
			FromScratch(world.root, light, &shapes);
			int rewritten = 0;
			for (const auto* s : shapes)
				if (s->casts && s->material >= 1.0f && !s->skinned && rewritten < 5)
					++g_meshVersion[s->mesh], ++rewritten;
			for (int i = 0; i < 200; ++i)
				rig.Frame(world.root, light, ++frame, now += 0.02);
			found += rig.probeMismatch;
		}
		Check(found >= 19, "F unreported rewrites are found");
		std::printf("F unreported rewrites found in %d of 20 worlds\n", found);
	}

	void Steady()
	{
		using namespace Util::SteadyLight;
		const float parent[3] = { 10, 20, 30 };
		double steady[3]{};
		Check(Follow(steady, false, { 14, 20, 30 }, { 4, 0, 0 }, parent, true, 2.0f, 0.05) && steady[0] == 10.0 && steady[2] == 30.0, "G rest point");
		Check(!Follow(steady, true, { 16, 20, 30 }, { 6, 0, 0 }, parent, true, 2.0f, 0.5) && steady[0] == 13.0, "G average");
		Check(!Follow(steady, true, { 316, 20, 30 }, { 6, 0, 0 }, parent, false, 2.0f, 0.5) && steady[0] == 316.0, "G jump");
		HeldRadius constant;
		bool same = true;
		for (int i = 0; i < 100; ++i)
			same &= constant.Update(6113.25f, i * 0.02) == 6113.25f;
		Check(same, "G a constant radius is itself");
		std::mt19937 rng(1);
		HeldRadius flicker;
		std::set<float> values;
		for (int i = 0; i < 100000; ++i) {
			const float r = std::uniform_real_distribution<float>(1874.0f, 2043.0f)(rng);
			const float held = flicker.Update(r, i * 0.02);
			Check(held >= r && held <= 2043.0f * HeldRadius::kStep * 1.001f, "G the held radius covers the light by at most a step");
			if (i > 1000)
				values.insert(held);
		}
		Check(values.size() == 1, "G a flickering radius is held");
		HeldRadius rising;  // by less than a step at a time: it is covered at once, always
		rising.Update(1000.0f, 0.0);
		for (float r = 1001.0f; r < 3000.0f; r *= 1.004f)
			Check(rising.Update(r, 1.0) >= r, "G a radius that rises a little is covered in the same frame");
		float held = 0.0f;
		for (int i = 0; i < 1000; ++i)
			held = flicker.Update(900.0f + static_cast<float>(i % 7), 2000.0 + i * 0.02);
		Check(held < 906.0f * HeldRadius::kStep * 1.001f && held >= 906.0f, "G it comes down after a while");
	}
}

int main()
{
	Steady();
	Footprints();
	SingleChanges();
	AtRest();
	Starts();
	FirstEntries();
	NestedStays();
	NoGrowth();
	MuchToMove();
	RoomsAtRest();
	Rooms();
	Races();
	LateGuests();
	FoundBefore();
	OwnWalks();
	Reasons();
	Views();
	NewView();
	ProbesFindErrors();
	RandomSequences();
	if (g_failures)
		for (const auto& [what, count] : g_failed)
			std::printf("%d FAILED: %s\n", count, what.c_str());
	else
		std::printf("all passed\n");
	return g_failures ? 1 : 0;
}
