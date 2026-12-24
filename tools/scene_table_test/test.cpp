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

	/// Characters::Update around the table's rules (Before, GivesWay, FitsAgain, BodyOnly) as a small model: characters walk in and out, the camera turns,
	/// the memory holds a part of them. Every frame: each part the game draws is traced or has its reason, one standing each; nobody a ray may meet
	/// is traced with an older pose; the memory is never exceeded; a still crowd settles.
	void Crowds()
	{
		struct Part
		{
			int id;
			std::uint64_t bytes;
			bool cutout;
			bool in = false, traced = false, held = false;
			std::uint32_t pose = 0;
			Why refused = Why::None;
			std::uint64_t need = 0;
		};
		struct Person
		{
			bool player = false, loaded = false, far = false;
			float at = 0.0f, side = 0.0f;
			std::uint32_t outside = 0;
			std::uint64_t need = 0;
			std::vector<Part> parts;
			T::Place place;
		};
		long worst = 0, evictions = 0, short_ = 0, stillEvictions = 0, frames = 0;
		for (int seed = 0; seed < 60; ++seed) {
			std::mt19937 rng(seed);
			auto unit = [&] { return static_cast<float>(rng() % 10000) / 10000.0f; };
			T::Roll roll;
			std::vector<Person> people(50);
			std::vector<char> address(50 * 8);
			for (int p = 0; p < 50; ++p) {
				people[p].player = p == 0;
				people[p].loaded = p == 0 || rng() % 2;
				people[p].at = p == 0 ? 0.0f : unit() * 9000.0f;
				people[p].side = unit() * 6.28f;
				const int parts = 2 + static_cast<int>(rng() % 6);
				for (int k = 0; k < parts; ++k)
					people[p].parts.push_back({ p * 8 + k, 200 + rng() % 3000, k >= parts / 2 });
			}
			const std::uint64_t limit = 15000 + rng() % 200000;
			std::uint64_t used = 0;
			float look = 0.0f;
			auto id = [&](const Part& a_part) { return static_cast<const void*>(&address[a_part.id]); };
			auto drop = [&](Part& a_part) {
				if (a_part.traced)
					roll.Untrace(id(a_part), Why::NotSeen);
				if (a_part.in)
					used -= a_part.bytes;
				if (a_part.held)
					roll.Drop(id(a_part));
				a_part.in = a_part.traced = a_part.held = false;
			};
			for (std::uint32_t frame = 1; frame <= 900; ++frame) {
				++frames;
				const bool still = frame > 600;  // nobody moves any more
				if (!still) {
					look += rng() % 40 == 0 ? unit() * 6.28f : 0.02f;
					for (auto& person : people) {
						if (!person.player) {
							person.at = std::max(20.0f, person.at + (unit() - 0.5f) * 120.0f);
							if (rng() % 300 == 0)
								person.loaded = !person.loaded;
						}
						if (rng() % 500 == 0) {  // other clothes: a new shape
							auto& part = person.parts[rng() % person.parts.size()];
							drop(part);
							part.refused = Why::None;
							part.bytes = 200 + rng() % 3000;
						}
					}
				}
				std::vector<int> order;
				std::vector<T::Place> places(people.size());
				for (int p = 0; p < static_cast<int>(people.size()); ++p) {
					auto& person = people[p];
					if (!person.loaded) {
						for (auto& part : person.parts) {
							drop(part);
							part.refused = Why::None;
						}
						person.need = 0;
						continue;
					}
					const bool reachable = person.player || std::cos(person.side - look) > -0.2f || person.at < 300.0f;
					person.outside = reachable ? 0 : person.outside + 1;
					person.far = !person.player && T::BodyOnly(person.far, person.at, 3150.0f);
					bool holds = false;
					for (const auto& part : person.parts)
						holds = holds || part.in;
					places[p] = { person.at, person.player, reachable, holds };
					order.push_back(p);
				}
				std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return T::Before(places[a], places[b]); });
				int captures = 0;
				std::uint64_t wanted = 0, coming = 0;
				std::vector<Part*> retiring;
				for (const int p : order) {
					auto& person = people[p];
					if (person.outside >= 8 && places[p].holds)
						continue;  // asleep
					for (auto& part : person.parts) {
						if (part.in)
							continue;
						if (part.refused == Why::Budget) {
							if (!T::FitsAgain(limit - used, std::max(part.need, person.need)))
								continue;
							part.refused = Why::None;
							person.need = 0;
						}
						if (captures >= 6)
							break;
						++captures;
						if (used + part.bytes <= limit) {
							used += part.bytes;
							part.in = true;
							part.pose = frame;
							continue;
						}
						part.refused = Why::Budget;
						part.need = part.bytes;
						wanted += part.bytes;
						while (coming < wanted) {
							const std::size_t other = T::GivesWay(places, static_cast<std::size_t>(p));
							if (other == SIZE_MAX)
								break;
							++evictions;
							stillEvictions += frame > 800 ? 1 : 0;
							people[other].need = 0;
							for (auto& theirs : people[other].parts)
								if (theirs.in) {
									people[other].need += theirs.bytes;
									theirs.refused = Why::Budget;
									theirs.need = theirs.bytes;
									retiring.push_back(&theirs);
								}
							coming += people[other].need;
							places[other].holds = false;
						}
					}
				}
				for (const int p : order)
					for (auto& part : people[p].parts) {
						const bool asleep = people[p].outside >= 8;
						if (part.in && !asleep)
							part.pose = frame;  // read and skinned this frame (or found unchanged)
						const Why why = part.in ? (people[p].far && part.cutout ? Why::FarParts : Why::None) : (part.refused != Why::None ? part.refused : Why::Building);
						if (!part.held) {
							roll.Hold(id(part), part.cutout ? Class::BodyCutout : Class::Body, why == Why::None ? Why::Building : why);
							part.held = true;
						}
						if (why == Why::None && !part.traced) {
							roll.Trace(id(part), T::Also::kCharacter);
							part.traced = true;
						} else if (why != Why::None && part.traced) {
							roll.Untrace(id(part), why);
							part.traced = false;
						} else if (why != Why::None)
							roll.Set(id(part), why);
					}
				roll.Publish(frame);
				const auto view = roll.Current();
				if (used > limit)
					Fail("crowd: past the memory");
				bool lacking = false;
				for (int p = 0; p < static_cast<int>(people.size()); ++p)
					for (const auto& part : people[p].parts) {
						const auto standing = view->Find(id(part));
						if (!people[p].loaded) {
							if (standing.why != Why::NotSeen)
								Fail("crowd: a standing of somebody who left");
							continue;
						}
						if (standing.Traced() != part.traced || (!standing.Traced() && standing.why != Why::Budget && standing.why != Why::FarParts && standing.why != Why::Building))
							Fail("crowd: a part neither traced nor with its reason");
						if (standing.Traced() && places[p].reachable && part.pose != frame)
							Fail("crowd: a ray may meet an older pose");
						lacking = lacking || standing.why == Why::Budget;
						if (people[p].player && standing.why == Why::Budget)
							++short_;
					}
				worst += lacking ? 1 : 0;
				for (auto* part : retiring)  // released after the frame's trace
					drop(*part);
			}
			if (roll.Faults() != 0)
				Fail("crowd: roll faults");
		}
		if (stillEvictions != 0)
			Fail("crowd: a still crowd keeps changing places");
		std::printf("crowds: %ld frames, %ld with somebody out for want of memory, %ld gave way; the player lacked a part in %ld\n", frames, worst, evictions, short_);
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
	Crowds();
	Captures(argc - 1, argv + 1);
	std::printf(g_failures ? "%d FAILED\n" : "all passed\n", g_failures);
	return g_failures != 0;
}
