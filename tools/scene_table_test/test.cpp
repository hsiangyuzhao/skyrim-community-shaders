// Offline check of src/Features/RayTracing/SceneTable.h (the plugin's own file): the class of every shape of recorded captures against the game's
// light-shadow rule, and the roll under random sequences. No game, no device.
//   run.sh <output folder> <capture folder>...
#include "Features/RayTracing/SceneTable.h"
#include "Features/RayTracing/ShapeClassify.h"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <fstream>
#include <map>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

using json = nlohmann::json;
namespace T = RayTracingSceneTable;
namespace F = T::ShaderFlag;
using T::Class;
using T::Why;

namespace
{
	int g_failures = 0;
	void Fail(const std::string& a_what)
	{
		if (++g_failures <= 40)
			std::printf("FAIL %s\n", a_what.c_str());
	}

	struct Reads
	{
		bool invisible = false, plant = false, mask = false, readable = false, billboard = false, hair = false, physics = false, face = false;
		bool Invisible() const { return invisible; }
		bool Plant() const { return plant; }
		bool WindowMask() const { return mask; }
		bool Readable() const { return readable; }
		bool Billboard() const { return billboard; }
		bool Hair() const { return hair; }
		bool Physics() const { return physics; }
		bool FacePart() const { return face; }
	};

	std::uint64_t Hex(const json& a_json, const char* a_key) { return a_json.contains(a_key) ? std::stoull(a_json[a_key].get<std::string>(), nullptr, 16) : 0; }

	struct Shape
	{
		T::Facts facts;
		Reads reads;
		float materialAlpha = 1.0f;
	};

	Shape Read(const json& s)
	{
		Shape out;
		auto& f = out.facts;
		const auto& in = s["inputs"];
		f.type = static_cast<std::uint8_t>(in.value("geometryType", 0));
		f.lighting = in.value("shaderProperty", std::string()) == "BSLightingShaderProperty";
		f.shaderFlags = f.lighting ? Hex(in, "shaderFlags") : 0;
		f.skinned = in.value("skinned", false);
		f.alphaTest = in.value("alphaTest", false);
		f.alphaBlend = in.value("alphaBlend", false);
		f.alphaThreshold = static_cast<std::uint8_t>(in.value("alphaThreshold", 0));
		f.radius = in.contains("worldBound") && in["worldBound"][3].is_number() ? in["worldBound"][3].get<float>() : 0.0f;
		out.materialAlpha = in.contains("materialAlpha") ? in["materialAlpha"].get<float>() : 1.0f;
		auto& r = out.reads;
		r.invisible = f.lighting && out.materialAlpha <= 1.0f / 255.0f;
		r.plant = s.value("vegetation", false);
		RayTracingShapeClass::WorldFacts w;
		w.lighting = f.lighting;
		if (s.contains("material"))
			w.diffusePath = s["material"].value("diffusePath", std::string());
		if (w.diffusePath.empty() && s.contains("alpha"))
			w.diffusePath = s["alpha"].value("texturePath", std::string());
		w.diffusePathRead = f.lighting && !w.diffusePath.empty();
		r.mask = RayTracingShapeClass::LegacyWindowMaskPath(w);
		r.readable = s.contains("alpha") && s["alpha"].contains("rtMaterial") && s["alpha"]["rtMaterial"].value("traceable", false);
		if (f.skinned)  // the recorded flag asks for the shape's own vertex buffer, which a skinned shape has not: its texture alone
			r.readable = s.contains("alpha") && s["alpha"].contains("texture");
		return out;
	}

	/// What the game puts into a lamp's shadow map (SkyrimSE 1.5.97: 1412CA110, 1412CA9C0, 1412C7220), of a shape it draws.
	bool GameCasts(const Shape& a_shape)
	{
		const auto& f = a_shape.facts;
		if (!f.lighting || f.type < 3 || f.type > 10)
			return false;
		const bool decal = (f.shaderFlags & (F::kDecal | F::kDynamicDecal)) != 0;
		constexpr std::uint64_t kHairTint = 1ull << 18, kDepthWrite = 1ull << 32, kTempRefraction = 1ull << 2;
		const bool hairline = decal && (f.shaderFlags & kHairTint) && (f.shaderFlags & kDepthWrite) && f.alphaBlend;
		if ((decal && !hairline) || (f.shaderFlags & (F::kRefraction | kTempRefraction)) || a_shape.materialAlpha < 1.0f)
			return false;
		return !f.alphaBlend || hairline;
	}

	void Captures(int a_count, char** a_folders)
	{
		std::map<std::string, std::map<std::string, long>> moved;  // what 54z recorded -> what the table says -> shapes
		std::map<std::string, long> notTraced;                     // cast by the game, not traced: the reason
		long shapes = 0, casts = 0, castsTraced = 0, given = 0;
		for (int a = 0; a < a_count; ++a) {
			const std::string dir = a_folders[a];
			std::ifstream manifestFile(dir + "/manifest.json"), metaFile(dir + "/meta.json"), in(dir + "/geometry/shapes.jsonl");
			if (!manifestFile || !in) {
				Fail(dir + ": no capture");
				continue;
			}
			const json manifest = json::parse(manifestFile), meta = json::parse(metaFile);
			json config;
			for (const auto& section : manifest["sections"])
				if (section.value("name", "") == "geometry" && section.contains("config"))
					config = section["config"];
			T::Switches on;
			on.foliage = config.value("foliage", 0) != 0;
			on.cutouts = config.value("cutouts", false);
			on.windowMasks = config.value("windowMasks", false) && meta.contains("cell") && meta["cell"].value("interior", false);
			on.edgesAsSolid = config.value("cutoutAsOpaque", true);
			std::string line;
			while (std::getline(in, line)) {
				const json s = json::parse(line);
				++shapes;
				const std::string was = s.value("skipReason", std::string());
				if (was == "hidden node" || was == "inactive child of a switch node" || was == "under a camera-facing billboard node") {
					++given;  // the walk's reasons: nothing recorded tells them again
					continue;
				}
				const Shape shape = Read(s);
				const auto answer = T::Classify(shape.facts, on, shape.reads);
				if (answer.Traced() != (answer.why == Why::None))
					Fail("an answer neither traced nor with a reason");
				const std::string now = answer.Traced() ? (answer.Cutout() ? "traced, cut-out" : "traced, solid") : T::Text(answer.why);
				const std::string before = s.value("accepted", false) ? (s.value("asAlpha", false) ? "traced, cut-out" : "traced, solid") : was;
				if (before != now)
					++moved[before][now];
				if (s.value("accepted", false) && !answer.Traced())
					Fail(dir + " " + s.value("shape", "") + ": traced before, now " + now);
				if (GameCasts(shape)) {
					++casts;
					if (answer.Traced())
						++castsTraced;
					else
						++notTraced[now];
				}
			}
		}
		std::printf("captures: %ld shapes (%ld with a reason of the walk); the game casts %ld, traced %ld\n", shapes, given, casts, castsTraced);
		for (const auto& [why, n] : notTraced)
			std::printf("  cast by the game and not traced: %7ld  %s\n", n, why.c_str());
		for (const auto& [before, to] : moved)
			for (const auto& [now, n] : to)
				std::printf("  recorded '%s' -> now '%s': %ld\n", before.c_str(), now.c_str(), n);
	}

	/// The roll under random holders: every shape has one standing, traced exactly while a holder traces it, and a published view does not change.
	void Rolls()
	{
		std::mt19937 rng(7);
		T::Roll roll;
		struct Holder
		{
			int shape;
			bool traces;
		};
		std::vector<Holder> holders;
		std::vector<char> address(64);
		auto id = [&](int a_shape) { return static_cast<const void*>(&address[a_shape]); };
		std::vector<std::pair<std::shared_ptr<const T::Roll::View>, std::map<int, T::Standing>>> kept;
		for (int step = 0; step < 400000; ++step) {
			const int what = static_cast<int>(rng() % 5);
			if (what == 0 || holders.empty()) {
				holders.push_back({ static_cast<int>(rng() % 64), false });
				roll.Hold(id(holders.back().shape), Class::Solid, rng() % 2 ? Why::Building : Why::Budget);
			} else {
				const std::size_t i = rng() % holders.size();
				auto& h = holders[i];
				if (what == 1 && !h.traces) {
					roll.Trace(id(h.shape), 0);
					h.traces = true;
				} else if (what == 2 && h.traces) {
					roll.Untrace(id(h.shape), Why::InactiveBranch);
					h.traces = false;
				} else if (what == 3 && !h.traces)
					roll.Set(id(h.shape), rng() % 2 ? Why::HeldBack : Why::Building);
				else if (what == 4 && (holders.size() > 40 || rng() % 3 == 0)) {
					if (h.traces)
						roll.Untrace(id(h.shape), Why::NotSeen);
					roll.Drop(id(h.shape));
					holders.erase(holders.begin() + static_cast<std::ptrdiff_t>(i));
				}
			}
			if (step % 97 == 0) {
				roll.Publish(static_cast<std::uint32_t>(step));
				const auto view = roll.Current();
				std::map<int, T::Standing> now;
				std::uint32_t traced = 0;
				for (int s = 0; s < 64; ++s) {
					bool held = false, traces = false;
					for (const auto& h : holders)
						if (h.shape == s) {
							held = true;
							traces = traces || h.traces;
						}
					now[s] = roll.Find(id(s));
					traced += traces ? 1u : 0u;
					if (now[s].Traced() != traces || (!held && now[s].why != Why::NotSeen) || view->Find(id(s)) != now[s])
						Fail("roll: a standing does not follow its holders");
				}
				if (traced != roll.TracedCount() || view->Frame() != static_cast<std::uint32_t>(step))
					Fail("roll: the count or the frame");
				kept.emplace_back(view, std::move(now));
				if (kept.size() > 8)
					kept.erase(kept.begin());
				for (const auto& [old, was] : kept)
					for (const auto& [s, standing] : was)
						if (old->Find(id(s)) != standing)
							Fail("roll: a published view changed");
			}
		}
		if (roll.Faults() != 0)
			Fail("roll: faults without a wrong call");
		roll.Trace(id(0), 0);
		for (const auto& h : holders)
			if (h.shape != 0 && !h.traces) {
				roll.Untrace(id(h.shape), Why::Building);
				break;
			}
		std::printf("roll: 400000 steps\n");

		// A reader on another thread while the roll is published.
		T::Roll shared;
		std::atomic<bool> stop{ false };
		std::atomic<int> torn{ 0 };
		std::thread reader([&] {
			while (!stop) {
				const auto view = shared.Current();
				const bool even = view->Frame() % 2 == 0;
				if (view->Frame() != 0 && view->Find(id(1)).Traced() != even)
					++torn;
			}
		});
		shared.Hold(id(1), Class::Solid, Why::Building);
		for (std::uint32_t frame = 1; frame < 200000; ++frame) {
			if (frame % 2 == 0)
				shared.Trace(id(1), 0);
			else if (frame > 1)
				shared.Untrace(id(1), Why::Building);
			shared.Publish(frame);
		}
		stop = true;
		reader.join();
		if (torn != 0)
			Fail("roll: a reader saw a frame's standing with another frame's number");
	}

	/// What the walks and the switches once decided by themselves: the geometry type of a character's part, a camera-facing node, a reference's kind.
	void Kinds()
	{
		auto is = [](const T::Answer& a_answer, Why a_why, const char* a_what) {
			if (a_answer.why != a_why || a_answer.Traced() != (a_why == Why::None))
				Fail(std::string(a_what) + ": " + (a_answer.Traced() ? "traced" : T::Text(a_answer.why)));
		};
		T::Switches on;
		on.foliage = on.cutouts = on.hair = on.physics = on.characterCutouts = true;
		T::Facts part;
		part.character = part.lighting = part.skinned = true;
		part.shaderFlags = T::ShaderFlag::kCastShadows | T::ShaderFlag::kSkinned;
		Reads reads;
		reads.readable = true;
		for (const std::uint8_t type : { T::GeometryType::kTriShape, T::GeometryType::kDynamicTriShape, T::GeometryType::kMeshLODTriShape, T::GeometryType::kMultiIndexTriShape,
				 T::GeometryType::kSubIndexTriShape }) {
			part.type = type;
			part.character = true;
			is(T::Classify(part, on, reads), Why::None, "a character's part of any triangle type");
			part.character = false;
			is(T::Classify(part, on, reads), Why::None, "a world object's skinned shape of any triangle type");
		}
		part.character = true;
		part.type = T::GeometryType::kParticles;
		is(T::Classify(part, on, reads), Why::Particles, "a character's particles");
		part.type = T::GeometryType::kTriShape;
		reads.billboard = true;
		is(T::Classify(part, on, reads), Why::Billboard, "a character's part under a camera-facing node");
		reads.billboard = false;
		part.character = part.skinned = false;
		is(T::Classify(part, on, reads), Why::MissingBone, "the skinned flag without bones");

		// Trees off: solids of plants stay out, with bones or without; their leaves follow Foliage.
		using T::Follow;
		T::KindSwitches kinds;
		kinds.trees = false;
		for (const bool skinned : { false, true }) {
			T::Facts trunk;
			trunk.type = T::GeometryType::kTriShape;
			trunk.lighting = true;
			trunk.skinned = skinned;
			trunk.shaderFlags = T::ShaderFlag::kCastShadows;
			const auto solid = T::Classify(trunk, on, reads);
			is(T::WithKind(solid, { Follow::Plant }, kinds), Why::KindOff, "a plant's solid with Trees off");
			is(T::WithKind(solid, { Follow::Movable }, kinds), Why::None, "a door with Trees off");
			trunk.alphaTest = true;
			Reads leaf;
			leaf.plant = leaf.readable = true;
			is(T::WithKind(T::Classify(trunk, on, leaf), { Follow::Plant }, kinds), Why::None, "leaves with Trees off and Foliage ray traced");
		}
		kinds = { false, true, true };
		is(T::WithKind(T::Answer{ Class::Solid }, { Follow::Baked }, kinds), Why::KindOff, "a wall with Buildings off");
		is(T::WithKind(T::Answer{ Class::Cutout }, { Follow::Baked }, kinds), Why::None, "a fence with Buildings off and Cut-outs on");
		is(T::WithKind(T::Answer{ Class::Solid }, { Follow::Movable, true }, kinds), Why::KindOff, "a hinged sign with Buildings off");
		is(T::WithKind(T::Answer{ Class::UntracedCutout, Why::CutoutsOff }, { Follow::Baked }, kinds), Why::CutoutsOff, "an answer that is no keeps its reason");
		if (T::NotDrawn(true, true) != Why::Hidden || T::NotDrawn(false, true) != Why::InactiveBranch || T::NotDrawn(false, false) != Why::None)
			Fail("what is not drawn");
		std::printf("kinds, types and nodes checked\n");
	}

	void Rows()
	{
		for (const auto& row : T::kSceneTable) {
			const bool any = row.sun || row.lamps || row.ambient || row.reflection;
			if (any != (row.source != T::Source::None) || any != (row.why == Why::None) || any != (T::MaskOf(row.cls) != 0))
				Fail("table: a row whose columns do not agree");
		}
		std::set<std::string> texts;
		for (const char* text : T::kWhyText)
			if (!texts.insert(text).second)
				Fail(std::string("table: a reason's text twice: ") + text);
	}
}

int main(int argc, char** argv)
{
	Rows();
	Rolls();
	Kinds();
	Captures(argc - 1, argv + 1);
	std::printf(g_failures ? "%d FAILED\n" : "all passed\n", g_failures);
	return g_failures != 0;
}
