// scene_walk_test: does the scene know, on the frame it happens, that the game stopped drawing a shape it holds, or draws it again? The plugin's own
// SceneWalk.h (the walk from above, the question from below) and SceneTable.h (the rule, the roll) over a small scene graph; what the game draws is
// written down here a second time, by hand (Draws).
//   run.sh <source tree> <output directory>     WALK_16E: the tree is 16ed0a3ff's, whose three callers each asked in their own words (below).
#include "engine.h"

#include "Features/RayTracing/SceneTable.h"
#include "Features/RayTracing/SceneWalk.h"

#include <cstdio>
#include <map>
#include <random>
#include <string>

namespace T = RayTracingSceneTable;
namespace W = RayTracingSceneWalk;
using T::Why;
namespace
{
	int g_failures = 0;
	void Fail(const std::string& a_what)
	{
		if (++g_failures <= 60)
			std::printf("FAIL %s\n", a_what.c_str());
	}

	/// What the game draws: attached up to the root, nothing hidden on the way, the drawn child at every switch node.
	Why Draws(const RE::NiAVObject* a_object, const RE::NiAVObject* a_root, bool a_shownRoot)
	{
		bool off = false;
		for (const RE::NiAVObject* at = a_object;; at = at->parent) {
			if (at->flags & 1u && !(a_shownRoot && at == a_root))
				return Why::Hidden;
			if (at == a_root)
				return off ? Why::InactiveBranch : Why::None;
			if (!at->parent)
				return Why::Hidden;
			if (const auto* node = dynamic_cast<const RE::NiSwitchNode*>(at->parent); node && node->index >= 0)
				off = off || node->index >= static_cast<int>(node->children.size()) || node->children[static_cast<std::size_t>(node->index)].object != at;
		}
	}

	enum Holder
	{
		kObject,  // a door, a sign, a tree, a cell's cut-out: Scene::Settle
		kBaked,   // a solid in a cell's chunk
		kSkin,    // a character's part or a banner, on a frame without a full scan
		kHolders
	};
	const char* kHolderName[] = { "an instance of its own", "baked into its cell", "moved by bones" };

#if defined(WALK_16E)
	/// 16ed0a3ff: Scene.cpp Settle, (nothing for a baked shape), Characters.cpp Attached.
	Why Asks(Holder a_holder, const RE::NiAVObject* a_object, const RE::NiAVObject* a_root, bool a_shownRoot, bool a_switched)
	{
		if (a_holder == kBaked)
			return Why::None;
		if (a_holder == kObject)
			return !a_object->parent || a_object->GetFlags().any(RE::NiAVObject::Flag::kHidden) ? Why::Hidden :
			       a_switched && !W::ShownBySwitches(a_object)                                    ? Why::InactiveBranch :
			                                                                                        Why::None;
		int depth = 0;
		for (const RE::NiAVObject* node = a_object; node && depth < 64; node = node->parent, ++depth) {
			if (node->GetFlags().any(RE::NiAVObject::Flag::kHidden) && !(a_shownRoot && node == a_root))
				return Why::Hidden;
			if (node == a_root)
				return Why::None;
		}
		return Why::Hidden;
	}
	void Keep(T::Roll& a_roll, const void* a_shape, Why a_away, bool& io_traced)
	{
		if (a_away == Why::None && !io_traced)
			a_roll.Trace(a_shape, 0);
		else if (a_away != Why::None && io_traced)
			a_roll.Untrace(a_shape, a_away);
		else if (a_away != Why::None)
			a_roll.Set(a_shape, a_away);
		io_traced = a_away == Why::None;
	}
#else
	Why Asks(Holder, const RE::NiAVObject* a_object, const RE::NiAVObject* a_root, bool a_shownRoot, bool)
	{
		return W::Drawn().Ask(a_object, a_root, a_shownRoot);
	}
	void Keep(T::Roll& a_roll, const void* a_shape, Why a_away, bool& io_traced) { T::Keep(a_roll, a_shape, 0, a_away, Why::None, io_traced); }
#endif

	/// root > a > b > shape and sibling; root > switch > (c > branch0 , branch1); a hidden node beside.
	struct Graph
	{
		RE::NiNode root, a, b, c, aside, above;
		RE::NiSwitchNode sw;
		RE::BSGeometry shape, sibling, branch0, branch1;
		Graph()
		{
			above.Attach(&root);
			root.Attach(&a);
			a.Attach(&b);
			b.Attach(&shape);
			b.Attach(&sibling);
			root.Attach(&sw);
			sw.Attach(&c);
			c.Attach(&branch0);
			sw.Attach(&branch1);
			root.Attach(&aside);
			aside.flags = 1;
		}
	};

	/// After the capture: what changes, and what every holder's shapes must answer on the very next frame.
	void Changes()
	{
		struct Step
		{
			const char* what;
			void (*change)(Graph&);
		};
		const Step steps[] = {
			{ "nothing", [](Graph&) {} },
			{ "the shape hidden", [](Graph& g) { g.shape.flags = 1; } },
			{ "the shape shown", [](Graph& g) { g.shape.flags = 0; } },
			{ "the node above it hidden", [](Graph& g) { g.b.flags = 1; } },
			{ "that node shown", [](Graph& g) { g.b.flags = 0; } },
			{ "a node two above hidden", [](Graph& g) { g.a.flags = 1; } },
			{ "both hidden", [](Graph& g) { g.b.flags = 1; } },
			{ "one of them shown", [](Graph& g) { g.b.flags = 0; } },
			{ "both shown", [](Graph& g) { g.a.flags = 0; } },
			{ "the root hidden", [](Graph& g) { g.root.flags = 1; } },
			{ "the root shown", [](Graph& g) { g.root.flags = 0; } },
			{ "a node above taken off", [](Graph& g) { RE::NiNode::Detach(&g.a); } },
			{ "put back", [](Graph& g) { g.root.Attach(&g.a); } },
			{ "moved under a hidden node", [](Graph& g) { RE::NiNode::Detach(&g.b); g.aside.Attach(&g.b); } },
			{ "that hidden node shown", [](Graph& g) { g.aside.flags = 0; } },
			{ "moved back", [](Graph& g) { RE::NiNode::Detach(&g.b); g.a.Attach(&g.b); } },
			{ "the other branch drawn", [](Graph& g) { g.sw.index = 1; } },
			{ "no branch drawn", [](Graph& g) { g.sw.index = 7; } },
			{ "the first branch again", [](Graph& g) { g.sw.index = 0; } },
			{ "moved under the undrawn branch", [](Graph& g) { g.sw.index = 1; RE::NiNode::Detach(&g.b); g.c.Attach(&g.b); } },
			{ "that branch drawn", [](Graph& g) { g.sw.index = 0; } },
			{ "that branch hidden", [](Graph& g) { g.c.flags = 1; } },
		};
		for (int holder = 0; holder < kHolders; ++holder)
			for (const bool shownRoot : { false, true }) {
				if (shownRoot && holder != kSkin)
					continue;  // the player's third-person 3D
				Graph g;
				T::Roll roll;
				const RE::BSGeometry* shapes[] = { &g.shape, &g.sibling, &g.branch0, &g.branch1 };
				const char* names[] = { "shape", "sibling", "branch 0", "branch 1" };
				bool traced[4]{}, switched[4]{ false, false, true, true };
				for (const auto* shape : shapes)
					roll.Hold(shape, T::Class::Solid, Why::Building);
				for (const auto& step : steps) {
					step.change(g);
					for (int i = 0; i < 4; ++i) {
						const Why should = Draws(shapes[i], &g.root, shownRoot);
						Keep(roll, shapes[i], Asks(static_cast<Holder>(holder), shapes[i], &g.root, shownRoot, switched[i]), traced[i]);
						if (const auto standing = roll.Find(shapes[i]); standing.why != should)
							Fail(std::string(kHolderName[holder]) + (shownRoot ? " (the player)" : "") + ", " + step.what + ", " + names[i] + ": '" + (standing.Traced() ? "traced" : T::Text(standing.why)) +
								 "', the game: " + (should == Why::None ? "draws it" : T::Text(should)));
					}
				}
				if (roll.Faults() != 0)
					Fail("the roll was called wrongly");
			}
		std::printf("changes after the capture: %zu steps\n", std::size(steps));
	}

	/// A solid hidden since its cell was captured, while the cell is captured anew: the old chunk still holds it (and casts its shadow), and an instance of its
	/// own is being made. Every frame each holder says what it knows; the entry must say the chunk's, and not change back and forth.
	void Recapture()
	{
#if !defined(WALK_16E)
		T::Roll roll;
		const int shape = 0;
		bool chunk = false, fresh = false, own = false;
		const auto is = [&](Why a_why, const char* a_when) {
			if (const auto why = roll.Find(&shape).why; why != a_why)
				Fail(std::string("captured anew, ") + a_when + ": '" + T::Text(why) + "', should be '" + T::Text(a_why) + "'");
		};
		roll.Hold(&shape, T::Class::Solid, Why::Building);
		T::Keep(roll, &shape, 0, Why::None, Why::None, chunk);
		is(Why::None, "before");
		T::Keep(roll, &shape, 0, Why::HiddenInChunk, Why::None, chunk);
		is(Why::HiddenInChunk, "hidden");
		roll.Hold(&shape, T::Class::Solid, Why::Building);  // a second capture that baked it again
		roll.Hold(&shape, T::Class::Solid, Why::Building);  // its own instance
		for (int frame = 0; frame < 3; ++frame) {
			T::Keep(roll, &shape, 0, Why::HiddenInChunk, Why::None, chunk);
			is(Why::HiddenInChunk, "the old chunk");
			T::Keep(roll, &shape, 0, Why::Hidden, Why::Building, fresh);
			is(Why::HiddenInChunk, "the new capture");
			T::Keep(roll, &shape, 0, Why::Hidden, Why::Building, own);
			is(Why::HiddenInChunk, "its own instance");
		}
		T::Keep(roll, &shape, 0, Why::None, Why::None, chunk);
		is(Why::None, "shown again");
		T::Keep(roll, &shape, 0, Why::HiddenInChunk, Why::None, chunk);
		roll.Drop(&shape, Why::NotSeen);  // the old capture goes
		T::Keep(roll, &shape, 0, Why::Hidden, Why::Building, fresh);
		T::Keep(roll, &shape, 0, Why::Hidden, Why::Building, own);
		is(Why::Hidden, "the old chunk gone");
		T::Keep(roll, &shape, 0, Why::None, Why::None, own);
		is(Why::None, "shown by its own instance");
		if (roll.Faults() != 0)
			Fail("captured anew: the roll was called wrongly");
#endif
	}

	/// The walk from above and the question from below give one answer, whatever the graph and whatever was asked before.
	void Random(int a_graphs)
	{
		long asked = 0;
		for (int seed = 0; seed < a_graphs; ++seed) {
			std::mt19937 rng(static_cast<unsigned>(seed));
			std::vector<std::unique_ptr<RE::NiNode>> nodes;
			std::vector<std::unique_ptr<RE::BSGeometry>> shapes;
			nodes.push_back(std::make_unique<RE::NiNode>());
			auto pick = [&] { return nodes[rng() % nodes.size()].get(); };
			for (int i = 0; i < 24; ++i) {
				auto* parent = pick();
				if (rng() % 4 == 0)
					nodes.push_back(std::make_unique<RE::NiSwitchNode>());
				else if (rng() % 12 == 0)
					nodes.push_back(std::make_unique<RE::NiBillboardNode>());
				else
					nodes.push_back(std::make_unique<RE::NiNode>());
				parent->Attach(nodes.back().get());
			}
			for (int i = 0; i < 30; ++i) {
				shapes.push_back(std::make_unique<RE::BSGeometry>());
				pick()->Attach(shapes.back().get());
			}
			const auto* root = nodes[0].get();
			for (int step = 0; step < 30; ++step) {
				const auto what = rng() % 5;
				if (what == 0)
					shapes[rng() % shapes.size()]->flags ^= 1u;
				else if (what == 1)
					pick()->flags ^= 1u;
				else if (what == 2) {
					auto* node = dynamic_cast<RE::NiSwitchNode*>(pick());
					if (node)
						node->index = static_cast<int>(rng() % 5) - 1;
				} else if (what == 3) {
					auto* shape = shapes[rng() % shapes.size()].get();
					RE::NiNode::Detach(shape);
					if (rng() % 4)
						pick()->Attach(shape);
				} else {
					auto* node = nodes[1 + rng() % (nodes.size() - 1)].get();
					auto* to = pick();
					bool below = false;
					for (const RE::NiAVObject* at = to; at; at = at->parent)
						below = below || at == node;
					RE::NiNode::Detach(node);
					if (!below && rng() % 4)
						to->Attach(node);
				}
				const bool shownRoot = rng() % 2 == 0;
				std::map<const RE::BSGeometry*, Why> above;
				W::Walk(nodes[0].get(), shownRoot, [&](const W::Met& a_met) {
					above[a_met.geometry] = T::NotDrawn(a_met.hiddenBy != nullptr, a_met.inactive);
					return true;
				});
#if !defined(WALK_16E)
				W::Drawn drawn;  // one for the whole frame: siblings share what is above them
#endif
				for (const auto& shape : shapes) {
					++asked;
					const Why should = Draws(shape.get(), root, shownRoot);
					const auto met = above.find(shape.get());
					if ((met != above.end() ? met->second : Why::Hidden) != should)
						Fail("random: the walk from above is wrong");
#if defined(WALK_16E)
					const Why got = Asks(kObject, shape.get(), root, shownRoot, true);
#else
					const Why got = drawn.Ask(shape.get(), root, shownRoot);
#endif
					if (got != should)
						Fail(std::string("random: from below '") + T::Text(got) + "', should be '" + T::Text(should) + "'");
				}
			}
		}
		std::printf("random graphs: %ld questions\n", asked);
	}
}

int main()
{
	Changes();
	Recapture();
	Random(2000);
	std::printf(g_failures ? "%d FAILED\n" : "all passed\n", g_failures);
	return g_failures != 0;
}
