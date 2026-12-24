// Offline check of src/Features/RayTracing/SceneTable.h (the plugin's own file): the class of every shape of recorded captures against the game's
// light-shadow rule, every state of the switches and of what is switched off by itself against every kind of object, the shapes the game draws that have no
// answer, the shaders' masks, and the roll under random sequences. No game, no device.
//   run.sh <output folder> <capture folder>...          TABLE_21E: the tree has 21e7a0459's rules (what its callers did is written in Old21e below)
#include "Features/RayTracing/Relevance.h"
#include "Features/RayTracing/SceneTable.h"
#include "Features/RayTracing/ShapeClassify.h"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <set>
#include <regex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using json = nlohmann::json;
namespace T = RayTracingSceneTable;
namespace F = T::ShaderFlag;
using T::Class;
using T::Follow;
using T::Why;

namespace
{
	int g_failures = 0;
	void Fail(const std::string& a_what)
	{
		if (++g_failures <= 90)
			std::printf("FAIL %s\n", a_what.c_str());
	}

#if defined(TABLE_21E)
#	include "old_21e.h"
#else
	using State = T::State;
	using Answer = T::Answer;
	using T::Unanswered;
	template <class R>
	T::Answer Judge(const T::Facts& a_facts, const T::Kind& a_owner, const State& a_on, const R& a_reads)
	{
		return T::Judge(a_facts, a_owner, a_on, a_reads);
	}
	bool Skins(const State&, const T::Kind&) { return true; }
#endif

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
		long shapes = 0, casts = 0, castsTraced = 0, given = 0, parts = 0, unanswered = 0;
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
			State on;
			on.foliage = config.value("foliage", 0) != 0;
			on.cutouts = config.value("cutouts", false);
			on.windowMasks = config.value("windowMasks", false) && meta.contains("cell") && meta["cell"].value("interior", false);
			on.edgesAsSolid = config.value("cutoutAsOpaque", true);
			on.buildings = config.value("buildings", true);
			on.objects = config.value("objects", true);
			on.trees = config.value("trees", false);
			on.foliageBoth = config.value("foliage", 0) == 2;
			on.hair = on.physics = on.characterCutouts = true;
			T::Roll roll;
			std::vector<const void*> drawn;
			std::vector<std::unique_ptr<char>> ids;
			auto met = [&](const T::Answer& a_answer) {
				ids.push_back(std::make_unique<char>());
				drawn.push_back(ids.back().get());
				roll.Hold(drawn.back(), a_answer.cls, a_answer.why);
				if (a_answer.Traced())
					roll.Trace(drawn.back(), 0);
			};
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
				const std::string kind = s.value("refKind", std::string("cell"));
				const auto answer = Judge(shape.facts, { kind == "cell" ? Follow::Baked : kind == "tree" ? Follow::Plant : Follow::Movable }, on, shape.reads);
				if (GameCasts(shape))
					met(answer);
				const bool noCast = !(shape.facts.shaderFlags & F::kCastShadows);
				if (answer.Traced() && noCast)
					Fail(dir + " " + s.value("shape", "") + ": traced, and it casts no shadows");
				if (GameCasts(shape) && !answer.Traced() && !noCast && on.cutouts && on.foliage && on.trees)
					Fail(dir + " " + s.value("shape", "") + ": the game casts it, every switch is on, and it is left out: " + T::Text(answer.why));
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
			std::ifstream people(dir + "/characters/shapes.jsonl");
			while (std::getline(people, line)) {
				const json s = json::parse(line);
				Shape shape = Read(s);
				const auto& legacy = s["record"]["legacy"];
				shape.reads.hair = legacy.value("hairKind", 0) != 0;
				shape.reads.physics = legacy.value("physics", false);
				const auto answer = Judge(shape.facts, { Follow::Actor }, on, shape.reads);
				++parts;
				if (!answer.Traced())
					Fail(dir + " " + s.value("shape", "") + ": a character's part traced before, now " + T::Text(answer.why));
				met(answer);
			}
			unanswered += static_cast<long>(Unanswered(drawn, [&](const void* a_id) { return roll.Find(a_id); }, [](const void*) { return false; }).size());
		}
		std::printf("captures: %ld shapes (%ld with a reason of the walk); the game casts %ld, traced %ld; %ld parts of characters; without an answer %ld\n", shapes, given, casts, castsTraced, parts,
			unanswered);
		if (unanswered != 0)
			Fail("captures: shapes the game draws without an answer");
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

	/// An object of the matrix: whose it is and what the rules read of it.
	struct Object
	{
		const char* name;
		T::Kind owner;
		T::Facts facts;
		Reads reads;
	};
	std::vector<Object> Objects()
	{
		std::vector<Object> out;
		enum
		{
			kBones = 1,
			kTest = 2,
			kBlend = 4,
			kLeaf = 8,
			kHair = 16,
			kCape = 32,
			kFace = 64,
			kBig = 128,
			kTwoSided = 256,
			kMask = 512,
			kBoard = 1024,
			kNoCast = 2048,
			kUnread = 4096,
			kTiny = 8192
		};
		auto add = [&](const char* a_name, T::Kind a_owner, int a_what) {
			Object o{ a_name, a_owner, {}, {} };
			o.facts.type = T::GeometryType::kTriShape;
			o.facts.lighting = true;
			o.facts.shaderFlags = ((a_what & kNoCast) ? 0 : F::kCastShadows) | ((a_what & kBones) ? F::kSkinned : 0) | ((a_what & kTwoSided) ? F::kTwoSided : 0);
			o.facts.skinned = (a_what & kBones) != 0;
			o.facts.alphaTest = (a_what & kTest) != 0;
			o.facts.alphaBlend = (a_what & kBlend) != 0;
			o.facts.alphaThreshold = 100;
			o.facts.radius = (a_what & kBig) ? 300.0f : (a_what & kTiny) ? 6.0f : 60.0f;
			o.reads.readable = !(a_what & kUnread);
			o.reads.mask = (a_what & kMask) != 0;
			o.reads.billboard = (a_what & kBoard) != 0;
			o.reads.plant = (a_what & kLeaf) != 0;
			o.reads.hair = (a_what & kHair) != 0;
			o.reads.physics = (a_what & kCape) != 0;
			o.reads.face = (a_what & kFace) != 0;
			out.push_back(o);
		};
		const T::Kind baked{ Follow::Baked }, moved{ Follow::Movable, true }, movable{ Follow::Movable }, plant{ Follow::Plant }, person{ Follow::Actor };
		add("wall", baked, 0);
		add("roof tile", baked, kTest | kBig);
		add("hinged sign", moved, 0);
		add("its cut-out", moved, kTest);
		add("door", movable, 0);
		add("its grille", movable, kTest);
		add("trunk", plant, 0);
		add("trunk, bones", plant, kBones);
		add("leaves", plant, kTest | kLeaf);
		add("leaves, bones", plant, kTest | kLeaf | kBones);
		add("ivy on a wall", baked, kTest | kLeaf);
		add("fence", baked, kTest);
		add("banner", baked, kTest | kBones);
		add("chain", baked, kBones);
		add("flag, movable", movable, kTest | kBones);
		add("trellis", baked, kBlend);
		add("body", person, kBones);
		add("fur trim", person, kBones | kTest);
		add("hair", person, kBones | kTest | kHair);
		add("cape", person, kBones | kCape);
		add("eyes", person, kBones | kTest | kFace);
		add("sword", person, 0);
		add("tiny cut-out", baked, kTest | kTiny);
		add("two-sided grille", baked, kTest | kBig | kTwoSided);
		add("window mask", baked, kTest | kMask);
		add("facing the camera", baked, kBoard);
		add("... on a person", person, kBones | kBoard);
		add("no-shadow floor", baked, kNoCast);
		add("no-shadow part", person, kBones | kNoCast);
		add("cut-out unread", baked, kTest | kUnread);
		add("leaves unread", plant, kTest | kLeaf | kUnread);
		return out;
	}

	/// Every state against every object: T = traced, with who draws it besides (f: forward cascades, c: sun cascades, p: a character's), else the reason.
	void Matrix()
	{
		const std::map<std::string, Why> reasons = { { "Kind", Why::KindOff }, { "Leaf", Why::PlantsOff }, { "Cut", Why::CutoutsOff }, { "Blend", Why::Blended },
			{ "Hair", Why::HairOff }, { "Cape", Why::PhysicsOff }, { "ChCut", Why::CharacterCutoutsOff }, { "Face", Why::FacePart }, { "Skin", Why::SkinningOff }, { "Board", Why::Billboard }, { "NoCast", Why::NoCastFlag }, { "Unread", Why::CutoutUnread },
#if defined(TABLE_21E)
			{ "Chars", Why::Count }
#else
			{ "Chars", Why::CharactersOff }
#endif
		};
		const auto objects = Objects();
		State all;
		all.trees = all.foliage = all.cutouts = all.hair = all.physics = all.characterCutouts = all.dropFaceParts = true;
		auto with = [&](auto&& a_change) {
			State on = all;
			a_change(on);
			return on;
		};
		struct Line
		{
			const char* name;
			State on;
			const char* expected;
		};
		//                                        wall tile sign cut  door gril trnk trnB leaf lefB ivy  fenc bann chain flag trel | body trim hair cape eyes sword | tiny 2side mask board pboard nocast pnocast unread unreadleaf
		const Line lines[] = {
			{ "everything on", all, "Tf Tf Tf Tf Tf Tf T T T T T Tf Tf Tf Tf Tf Tp Tp Tp Tp Face Tp Tf Tf Tf Board Board NoCast NoCast Unread Unread" },
			{ "Buildings off", with([](State& s) { s.buildings = false; }), "Kind Tf Kind Tf Tf Tf T T T T T Tf Tf Kind Tf Tf Tp Tp Tp Tp Face Tp Tf Tf Tf Board Board NoCast NoCast Unread Unread" },
			{ "Objects off", with([](State& s) { s.objects = false; }), "Tf Tf Tf Tf Kind Kind T T T T T Tf Tf Tf Kind Tf Tp Tp Tp Tp Face Tp Tf Tf Tf Board Board NoCast NoCast Unread Unread" },
			{ "plants: shadow map", with([](State& s) { s.trees = s.foliage = false; }), "Tf Tf Tf Tf Tf Tf Kind Kind Leaf Leaf Leaf Tf Tf Tf Tf Tf Tp Tp Tp Tp Face Tp Tf Tf Tf Board Board NoCast NoCast Unread Leaf" },
			{ "plants: trunks only", with([](State& s) { s.foliage = false; }), "Tf Tf Tf Tf Tf Tf T T Leaf Leaf Leaf Tf Tf Tf Tf Tf Tp Tp Tp Tp Face Tp Tf Tf Tf Board Board NoCast NoCast Unread Leaf" },
			{ "plants: both", with([](State& s) { s.foliageBoth = true; }), "Tf Tf Tf Tf Tf Tf T T Tc Tc Tc Tf Tf Tf Tf Tf Tp Tp Tp Tp Face Tp Tf Tf Tf Board Board NoCast NoCast Unread Unread" },
			{ "Cut-outs off", with([](State& s) { s.cutouts = false; }), "Tf Tf Tf Cut Tf Cut T T T T T Cut Cut Tf Cut Blend Tp Tp Tp Tp Face Tp Cut Cut Cut Board Board NoCast NoCast Cut Unread" },
			{ "Cut-outs off, indoors", with([](State& s) { s.cutouts = false; s.windowMasks = true; }), "Tf Tf Tf Cut Tf Cut T T T T T Cut Cut Tf Cut Blend Tp Tp Tp Tp Face Tp Cut Cut Tf Board Board NoCast NoCast Cut Unread" },
			{ "Cut-outs, Buildings off", with([](State& s) { s.cutouts = s.buildings = false; }), "Kind Kind Kind Cut Tf Cut T T T T T Cut Cut Kind Cut Blend Tp Tp Tp Tp Face Tp Cut Cut Cut Board Board NoCast NoCast Cut Unread" },
			{ "Characters off", with([](State& s) { s.characters = false; }), "Tf Tf Tf Tf Tf Tf T T T T T Tf Tf Tf Tf Tf Chars Chars Chars Chars Chars Chars Tf Tf Tf Board Chars NoCast Chars Unread Unread" },
			{ "no skinning", with([](State& s) { s.skinning = false; }), "Tf Tf Tf Tf Tf Tf T Skin T Skin T Tf Skin Skin Skin Tf Skin Skin Skin Skin Skin Skin Tf Tf Tf Board Skin NoCast Skin Unread Unread" },
			{ "no skinning, Characters off", with([](State& s) { s.skinning = s.characters = false; }), "Tf Tf Tf Tf Tf Tf T Skin T Skin T Tf Skin Skin Skin Tf Skin Skin Skin Skin Skin Skin Tf Tf Tf Board Skin NoCast Skin Unread Unread" },
			{ "cut-out fault", with([](State& s) { s.foliage = s.cutouts = s.characterCutouts = false; }), "Tf Tf Tf Cut Tf Cut T T Leaf Leaf Leaf Cut Cut Tf Cut Blend Tp ChCut ChCut Tp ChCut Tp Cut Cut Cut Board Board NoCast NoCast Cut Leaf" },
			{ "Hair off", with([](State& s) { s.hair = false; }), "Tf Tf Tf Tf Tf Tf T T T T T Tf Tf Tf Tf Tf Tp Tp Hair Tp Face Tp Tf Tf Tf Board Board NoCast NoCast Unread Unread" },
			{ "Physics parts off", with([](State& s) { s.physics = false; }), "Tf Tf Tf Tf Tf Tf T T T T T Tf Tf Tf Tf Tf Tp Tp Tp Cape Face Tp Tf Tf Tf Board Board NoCast NoCast Unread Unread" },
			{ "tiny face parts kept", with([](State& s) { s.dropFaceParts = false; }), "Tf Tf Tf Tf Tf Tf T T T T T Tf Tf Tf Tf Tf Tp Tp Tp Tp Tp Tp Tf Tf Tf Board Board NoCast NoCast Unread Unread" },
			{ "everything off", with([](State& s) { s = State{}; s.buildings = s.objects = s.characters = false; }),
				"Kind Kind Kind Cut Kind Cut Kind Kind Leaf Leaf Leaf Cut Cut Kind Cut Blend Chars Chars Chars Chars Chars Chars Cut Cut Cut Board Chars NoCast Chars Cut Leaf" },
		};
		int cells = 0, wrong = 0, unanswered = 0;
		for (const auto& line : lines) {
			std::istringstream in(line.expected);
			T::Roll roll;
			std::vector<const void*> drawn;
			for (const auto& object : objects) {
				std::string expected;
				in >> expected;
				const auto answer = Judge(object.facts, object.owner, line.on, object.reads);
				++cells;
				std::string got = answer.Traced() ? "T" : "";
				if (answer.Traced())
					got += answer.also == T::Also::kForward ? "f" : answer.also == T::Also::kCascades ? "c" : answer.also == T::Also::kCharacter ? "p" : answer.also == 0 ? "" : "?";
				else {
					got = std::string("'") + T::Text(answer.why) + "'";
					for (const auto& [name, why] : reasons)
						if (why == answer.why)
							got = name;
				}
				if (got != expected) {
					++wrong;
					Fail(std::string("matrix: ") + line.name + ", " + object.name + ": " + got + ", should be " + expected);
				}
				drawn.push_back(&object);
				if (!Skins(line.on, object.owner))
					continue;  // its path does not run: nobody meets it
				roll.Hold(&object, answer.cls, answer.why);
				if (answer.Traced())
					roll.Trace(&object, answer.also);
			}
			const auto open = Unanswered(drawn, [&](const void* a_id) { return roll.Find(a_id); }, [](const void*) { return false; });
			unanswered += static_cast<int>(open.size());
			for (const void* id : open)
				Fail(std::string("no answer: ") + line.name + ", " + static_cast<const Object*>(id)->name);
		}
		std::printf("matrix: %d cells, %d wrong; drawn by the game without an answer: %d\n", cells, wrong, unanswered);

		// Every combination of the switches: what must hold in all of them.
		long states = 0;
		for (unsigned bits = 0; bits < (1u << 13); ++bits) {
			State on;
			bool* flags[] = { &on.buildings, &on.objects, &on.trees, &on.foliage, &on.foliageBoth, &on.cutouts, &on.windowMasks, &on.characters, &on.hair, &on.physics,
				&on.characterCutouts, &on.dropFaceParts, &on.skinning };
			for (unsigned b = 0; b < 13; ++b)
				*flags[b] = (bits >> b) & 1u;
			if (on.foliageBoth && !on.foliage)
				continue;
			++states;
			std::map<std::string, Answer> a;
			for (const auto& object : objects) {
				auto& answer = a[object.name] = Judge(object.facts, object.owner, on, object.reads);
				if (answer.Traced() != (answer.why == Why::None) || (!answer.Traced() && answer.also != 0))
					Fail(std::string("every state: neither traced nor with a reason: ") + object.name);
				if (answer.why == Why::NotSeen)
					Fail(std::string("every state: no answer: ") + object.name);
				for (const std::uint8_t type : { T::GeometryType::kMeshLODTriShape, T::GeometryType::kMultiIndexTriShape, T::GeometryType::kSubIndexTriShape }) {
					auto facts = object.facts;
					facts.type = type;
					if (Judge(facts, object.owner, on, object.reads).why != answer.why)
						Fail(std::string("every state: the triangle type decides: ") + object.name);
				}
			}
			auto same = [&](const char* a_one, const char* a_other, const char* a_what) {
				if (a[a_one].why != a[a_other].why || a[a_one].also != a[a_other].also)
					Fail(std::string("every state: ") + a_what);
			};
			if (on.skinning) {
				same("trunk", "trunk, bones", "bones change a trunk's answer");
				same("leaves", "leaves, bones", "bones change leaves' answer");
				same("fence", "banner", "bones change a cut-out's answer");
				same("wall", "chain", "bones change a solid's answer");
				same("its grille", "flag, movable", "bones change a movable cut-out's answer");
			}
			same("fence", "its cut-out", "a cut-out of a static that moves is no other than one that stands");
		}
		std::printf("every state: %ld states\n", states);
	}

	/// The lamps' rays pass through cut-outs outdoors at the lower qualities: a standing must say so.
	void Lamps()
	{
#if defined(TABLE_21E)
		Fail("lamps: a standing cannot say that the lamps' rays leave a cut-out out");
#else
		const char ids[3]{};
		T::Roll roll;
		const Class classes[3] = { Class::Solid, Class::Cutout, Class::BodyCutout };
		for (int i = 0; i < 3; ++i) {
			roll.Hold(&ids[i], classes[i], Why::Building);
			roll.Trace(&ids[i], T::Also::kForward);
		}
		for (const bool on : { true, false, true }) {
			roll.SetLampCutouts(on);
			roll.Publish(1);
			for (int i = 0; i < 3; ++i)
				if (const auto s = roll.Current()->Find(&ids[i]); !s.Traced() || s.Lamps() != (on || i == 0) || s != roll.Find(&ids[i]))
					Fail("lamps: a standing does not say whether the lamps' rays meet it");
		}
#endif
	}

	/// How a reference's shapes follow it, for every form type.
	void Follows()
	{
		const std::map<int, Follow> known = { { 0x1C, Follow::Baked }, { 0x22, Follow::Baked }, { 0x28, Follow::Baked }, { 0x2B, Follow::Actor }, { 0x26, Follow::Plant }, { 0x27, Follow::Plant },
			{ 0x17, Follow::Item }, { 0x1A, Follow::Item }, { 0x1B, Follow::Item }, { 0x1E, Follow::Item }, { 0x20, Follow::Item }, { 0x21, Follow::Item }, { 0x29, Follow::Item }, { 0x2A, Follow::Item },
			{ 0x2D, Follow::Item }, { 0x2E, Follow::Item }, { 0x30, Follow::Item }, { 0x34, Follow::Item } };
		for (int type = 0; type < 256; ++type) {
			const auto it = known.find(type);
			if (T::FollowOf(static_cast<std::uint8_t>(type)) != (it != known.end() ? it->second : Follow::Movable))
				Fail("form type " + std::to_string(type) + " follows its reference in another way");
		}
	}

	/// Which rays meet what: the table's columns, the instance masks, the masks of every kind of ray in every kind of frame, and how far the kinds reach.
	void Masks()
	{
		namespace M = T::Mask;
		namespace R = RayTracingRelevance;
		const std::set<Class> all = { Class::Solid, Class::SolidEdges, Class::Cutout, Class::PlantCutout, Class::WindowMask, Class::BlendCutout, Class::Body, Class::BodyCutout, Class::Skin, Class::SkinCutout };
		for (const auto& row : T::kSceneTable) {
			const bool every = all.contains(row.cls), land = row.cls == Class::Land;
			if (row.sun != every || row.lamps != every || row.ambient != every || row.reflection != (every || land))
				Fail("table: another ray stops at class " + std::to_string(static_cast<int>(row.cls)));
			for (const bool npc : { false, true }) {
				const bool person = row.cls == Class::Body || row.cls == Class::BodyCutout;
				if (T::MaskOf(row.cls, npc) != (person ? (npc ? 0x04u : 0x02u) : every ? 0x01u : land ? 0x08u : 0x00u))
					Fail("mask: class " + std::to_string(static_cast<int>(row.cls)) + (npc ? " of an NPC" : ""));
			}
		}
		const std::map<R::Rays, int> reach = { { R::Rays::Sun, R::kNear | R::kToSun }, { R::Rays::Lamps, R::kNear | R::kToLamps }, { R::Rays::Ambient, R::kNear }, { R::Rays::Reflection, R::kAnywhere },
			{ R::Rays::Hair, R::kNear | R::kToSun | R::kToLamps }, { R::Rays::Fog, R::kToSun | R::kToLamps } };
		for (const auto& kind : R::kRayKinds)
			if (kind.reach != reach.at(kind.rays))
				Fail(std::string("reach: ") + kind.shader);
		for (int bits = 0; bits < 64; ++bits) {
			const bool sun = bits & 1, lamps = bits & 2, ambient = bits & 4, reflect = bits & 8, people = bits & 16, player = bits & 32;
			const auto masks = R::MasksOf({ sun, lamps, ambient, reflect, people, player });
			const std::uint32_t expected[] = { sun ? 7u : 0u, lamps ? 7u : 0u, ambient ? 7u : 0u, reflect ? 9u | (people ? 4u | (player ? 2u : 0u) : 0u) : 0u, sun || lamps ? 7u : 0u, sun || lamps ? 7u : 0u };
			for (std::size_t k = 0; k < std::size(expected); ++k)
				if (masks[k] != expected[k])
					Fail("rays of frame " + std::to_string(bits) + ": kind " + std::to_string(k));
		}
	}

	/// What each reason means to somebody who sees the game draw the shape.
	void Verdicts()
	{
#if !defined(TABLE_21E)
		const std::set<Why> open = { Why::NotSeen, Why::Hidden, Why::HiddenInChunk, Why::InactiveBranch, Why::Building, Why::HeldBack };
		for (int why = 0; why < static_cast<int>(Why::Count); ++why)
			for (const bool changing : { false, true }) {
				T::Standing standing;
				standing.why = static_cast<Why>(why);
				if (T::VerdictOf(standing, changing) != (!open.contains(standing.why) ? T::Verdict::Answered : changing ? T::Verdict::Pending : T::Verdict::Unanswered))
					Fail(std::string("verdict: '") + T::Text(standing.why) + "'");
			}
#endif
	}

	/// Markers of the editor: the game hides them (SkyrimSE 1401D17D0), and hidden is a reason of its own, whatever the shape.
	void NotDrawn()
	{
		if (T::NotDrawn(true, true) != Why::Hidden || T::NotDrawn(false, true) != Why::InactiveBranch || T::NotDrawn(false, false) != Why::None)
			Fail("what is not drawn");
		T::Facts broken;
		broken.type = T::GeometryType::kTriShape;
		broken.lighting = true;
		broken.shaderFlags = F::kCastShadows | F::kSkinned;
		if (Judge(broken, { Follow::Baked }, State{}, Reads{}).why != Why::MissingBone)
			Fail("the skinned flag without bones");
	}

	/// The shaders say the same: the instance masks, and every shader that traces the scene is a kind of ray.
	void Shaders(const std::string& a_tree)
	{
		const std::string rt = a_tree + "/src/Features/RayTracing/";
		auto text = [](const std::string& a_path) {
			std::ifstream in(a_path, std::ios::binary);
			return std::string(std::istreambuf_iterator<char>(in), {});
		};
		std::smatch m;
		const std::string constants = text(rt + "Shaders/RayLibConstants.hlsli");
		auto value = [&](const char* a_name) {
			return std::regex_search(constants, m, std::regex(std::string(a_name) + " = (0x[0-9A-Fa-f]+)u")) ? static_cast<std::uint32_t>(std::stoul(m[1].str(), nullptr, 16)) : ~0u;
		};
		if (value("kSceneMask") != T::Mask::kWorld || value("kCharacterMasks") != (T::Mask::kPlayer | T::Mask::kNpc) || value("kNpcMask") != T::Mask::kNpc)
			Fail("shaders: RayLibConstants.hlsli has other instance masks than SceneTable.h");
		// Every instance mask written as a number in a shader, by its name (words, not meaning: a mask written another way is not found).
		const std::map<std::string, std::uint32_t> literals = { { "TraceAOCS g_aoCharMask", 0x06 }, { "TraceFogCS kSunMask", 0xF7 }, { "TraceHairCS g_recvMask", 0x06 }, { "TracePointLightsCS RL_MASK", 0xF7 },
			{ "TraceReflectCS kTerrainMask", T::Mask::kReflectionOnly }, { "TraceShadowsCS kCharacterMask", T::Mask::kPlayer }, { "TraceShadowsCS kAllCharacters", T::Mask::kPlayer | T::Mask::kNpc },
			{ "TraceShadowsCS RT_SCENE_MASK", 0xF7 }, { "TraceShadowsCS RL_MASK", 0xF7 } };
		std::map<std::string, std::uint32_t> found;
		const std::regex literal("(?:static (?:const )?uint |define +)(\\w*(?:[mM]ask|MASK|kAllCharacters)\\w*) *=? *0x([0-9A-Fa-f]+)");
		std::set<std::string> named, traces;
		for (const auto& kind : RayTracingRelevance::kRayKinds)
			named.insert(kind.shader);
		std::error_code error;
		for (const auto& file : std::filesystem::directory_iterator(rt + "Shaders", error)) {
			const auto name = file.path().stem().string();
			if (file.path().extension() != ".hlsl" || name == "SelfTestCS")  // (a triangle of its own)
				continue;
			const auto code = text(file.path().string());
			if (std::regex_search(code, std::regex("TraceRayInline|RayLib\\w*\\.(hlsli|inl)|Visibility\\.hlsli")) &&
				std::regex_search(code, std::regex("RaytracingAccelerationStructure|TraceRayInline|LightVisibility|ClosestHit")))
				traces.insert(name);
			for (auto it = std::sregex_iterator(code.begin(), code.end(), literal); it != std::sregex_iterator(); ++it)
				found[name + " " + (*it)[1].str()] = static_cast<std::uint32_t>(std::stoul((*it)[2].str(), nullptr, 16));
		}
		if (found != literals)
			Fail("shaders: an instance mask written in a trace shader is not the table's");
		if (traces.empty() || named != traces)
			Fail("shaders: the shaders that trace the scene are not those of kRayKinds");
		std::printf("shaders: %zu trace the scene\n", traces.size());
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
	Matrix();
	Follows();
	Masks();
	Verdicts();
	Lamps();
	NotDrawn();
	Shaders(argc > 1 ? argv[1] : ".");
	Captures(argc - 2, argv + 2);
	std::printf(g_failures ? "%d FAILED\n" : "all passed\n", g_failures);
	return g_failures != 0;
}
