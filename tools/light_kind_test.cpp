// Offline proof of src/Utils/LightKind.h and LightSwitch.h. No game, no device.
//  A  every rule of Decide, the order of the rules, what is Unknown and when
//  B  an actor's light is a status glow only on proof
//  C  which surface counts as a flame, a glow, window glass
//  D  identity: load order, light plugins, another node
//  E  Judge: every kind x single / place / whole game / brightness / editor / shadow map
//  F  the fade: exact at rest, never dark then lit, the longest wait
//  G  with no rule nothing is touched: the factor is exactly 1 and a list keeps every entry
// With two files (refout\tmp\lightsources\half1: facts.tsv ident.tsv) also:
//  H  every light indoors of the load order gets one kind; the counts per kind
//  I  the captured lights: no two with one identity, the same ones found again on another day, and what another lighting mod leaves
// Build (x64 Native Tools prompt, in the repo): cl /std:c++20 /EHsc /O2 /W4 /WX /nologo /I src tools\light_kind_test.cpp && light_kind_test.exe
#include "Utils/LightSwitch.h"

#include <cstdio>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

using namespace LightKind;
using Why = Verdict::Why;

static int g_failed = 0, g_checks = 0;
#define CHECK(x)                                                     \
	do {                                                             \
		++g_checks;                                                  \
		if (!(x)) {                                                  \
			++g_failed;                                              \
			std::printf("FAILED %s:%d  %s\n", __FILE__, __LINE__, #x); \
		}                                                            \
	} while (false)

static Facts Placed()
{
	Facts f;
	f.readable = f.owner = f.bodyless = f.interior = f.around.known = true;
	f.radius = 300.0f;
	return f;
}
static Facts OnObject()
{
	Facts f;
	f.readable = f.owner = f.interior = f.objectKnown = true;
	f.radius = 300.0f;
	return f;
}

static void TestDecide()
{
	CHECK(Decide(Facts{}) == Kind::Unknown);
	Facts f;
	f.readable = true;
	CHECK(Decide(f) == Kind::Projectile);  // nobody's
	f.owner = f.transient = true;
	CHECK(Decide(f) == Kind::Projectile);

	f = OnObject();
	CHECK(Decide(f) == Kind::OtherEmitter);
	f.objectFlame = true;
	CHECK(Decide(f) == Kind::FlameFixture);
	f.objectPane = true;
	f.paneDistance = 200.0f;
	CHECK(Decide(f) == Kind::FlameFixture);  // a candle's glow, not glass
	f.followsSky = true;
	CHECK(Decide(f) == Kind::ObjectWindowFill);
	f.paneDistance = 200.5f;
	CHECK(Decide(f) == Kind::FlameFixture);
	f.paneDistance = 50.0f;
	f.projected = true;
	CHECK(Decide(f) == Kind::FlameFixture);
	f.projected = false;
	f.interior = false;
	CHECK(Decide(f) == Kind::FlameFixture);
	f.objectFlame = false;
	CHECK(Decide(f) == Kind::WindowGlow);
	f.followsSky = false;  // a dwarven lamp outdoors
	CHECK(Decide(f) == Kind::OtherEmitter);
	f.objectKnown = false;
	CHECK(Decide(f) == Kind::Unknown);

	f = Placed();
	CHECK(Decide(f) == Kind::NoSource && NeedsSurroundings(f));
	f.around.pane = 100.0f;
	CHECK(Decide(f) == Kind::WindowFill);
	f.around.lit = 100.0f;
	CHECK(Decide(f) == Kind::GlowCompanion);
	f.around.lit = -1.0f;
	f.around.glow = 200.0f;
	CHECK(Decide(f) == Kind::GlowCompanion);
	f.around.flame = 200.0f;
	CHECK(Decide(f) == Kind::FlameCompanion);
	f.followsSky = true;
	CHECK(Decide(f) == Kind::WindowFill);
	f.around.pane = -1.0f;
	CHECK(Decide(f) == Kind::SkyFill);
	f.around.known = false;
	CHECK(Decide(f) == Kind::Unknown);
	f.projected = f.spot = true;
	f.radius = 4096.0f;
	CHECK(Decide(f) == Kind::Unknown && NeedsSurroundings(f));
	f.radius = 4097.0f;
	CHECK(Decide(f) == Kind::SunBeam && !NeedsSurroundings(f));

	for (int k = 0; k < static_cast<int>(Kind::Count); ++k)
		CHECK(FromKey(KeyOf(static_cast<Kind>(k))) == static_cast<Kind>(k));
	CHECK(FromKey("") == Kind::Unknown && FromKey("flame") == Kind::Unknown);
	// Every kind belongs to a group but Unknown.
	for (int k = 1; k < static_cast<int>(Kind::Count); ++k)
		CHECK(GroupOf(static_cast<Kind>(k)) != Group::None);
	CHECK(GroupOf(Kind::OtherEmitter, true) == Group::Fixtures && GroupOf(Kind::OtherEmitter) == Group::OtherEmitters);
}

static void TestActor()
{
	for (int bits = 0; bits < 32; ++bits) {
		Facts f;
		f.readable = f.owner = f.actor = true;
		f.onActor = { (bits & 1) != 0, (bits & 2) != 0, (bits & 4) != 0, (bits & 8) != 0, (bits & 16) != 0 };
		const Kind kind = Decide(f);
		const Kind expected = (bits & 1) ? Kind::LightSpell : (bits & 2) ? Kind::CastingHand : (bits & 4) ? Kind::HeldLight : (bits & 8) ? Kind::EquipmentGlow : (bits & 16) ? Kind::StatusGlow : Kind::Unknown;
		CHECK(kind == expected);
		CHECK(!NeedsSurroundings(f));
		// A torch or a light spell that is recognised at all is never dimmed or left without a shadow with the status glows.
		if (bits & 7)
			CHECK(GroupOf(kind) != Group::StatusGlow);
		f.readable = false;
		CHECK(Decide(f) == Kind::Unknown);
	}
}

static void TestSurfaces()
{
	Emitter e{};
	SurfaceFacts s;
	CHECK(!EmitterOf(s, e));
	s.effectShader = s.particles = s.additive = true;
	CHECK(EmitterOf(s, e) && e == Emitter::Flame);
	s.particles = false;  // a light shaft or a web
	CHECK(!EmitterOf(s, e));
	s.particles = true;
	s.additive = false;  // smoke
	CHECK(!EmitterOf(s, e));
	s = {};
	s.lightingShader = s.glowMap = true;
	CHECK(!EmitterOf(s, e));
	s.emission = 1.0f;
	CHECK(EmitterOf(s, e) && e == Emitter::Glow);
	s.glowMap = false;
	s.ownEmit = true;  // plain self-lit: not a source
	CHECK(!EmitterOf(s, e));
	s.pbr = true;
	CHECK(!EmitterOf(s, e));
	s.pbrEmission = true;
	CHECK(EmitterOf(s, e) && e == Emitter::Glow);
	s = {};
	s.lightingShader = s.external = true;  // at night too
	CHECK(EmitterOf(s, e) && e == Emitter::External);

	Surroundings a;
	const float p[3] = { 0, 0, 0 };
	Consider(p, { Source::Type::Glow, { 260, 0, 0 }, 50.0f }, a);
	CHECK(a.glow < 0.0f);
	Consider(p, { Source::Type::Glow, { 250, 0, 0 }, 50.0f }, a);
	CHECK(a.glow == 200.0f);
	Consider(p, { Source::Type::Glow, { 30, 0, 0 }, 50.0f }, a);
	CHECK(a.glow == 0.0f && a.flame < 0.0f && a.lit < 0.0f && a.pane < 0.0f);
}

static void TestIdentity()
{
	CHECK(LocalId(0x0A9AA5FEu) == 0x9AA5FEu && LocalId(0x3C9AA5FEu) == 0x9AA5FEu);
	CHECK(LocalId(0xFE012800u) == 0x800u && LocalId(0xFE7FF800u) == 0x800u);
	CHECK(MadeByTheGame(0xFF000801u) && !MadeByTheGame(0xFE000801u));
	CHECK(LowerCase("Skyrim.ESM") == "skyrim.esm");
	Switches s;
	const Identity a{ { "a.esp", 1 }, "LP_Light[x|y]#0" };
	s.lights.push_back({ a, {}, "", "", Kind::FlameFixture });
	CHECK(s.Lists(a));
	CHECK(!s.Lists({ { "a.esp", 1 }, "LP_Light[x|y]#1" }) && !s.Lists({ { "b.esp", 1 }, a.node }) && !s.Lists({ { "a.esp", 2 }, a.node }) && !s.Lists({}));
	s.scenes.push_back({ { "a.esp", 9 }, Kind::SkyFill, "" });
	s.scenes.push_back({ { "a.esp", 9 }, Kind::StatusGlow, "" });  // cannot be: ignored
	CHECK(s.KindsOff({ "a.esp", 9 }) == Switches::Bit(Kind::SkyFill) && s.KindsOff({ "a.esp", 8 }) == 0);
}

static void TestJudge()
{
	for (int k = 0; k < static_cast<int>(Kind::Count); ++k) {
		const Kind kind = static_cast<Kind>(k);
		const bool placed = SceneKind(kind);
		CHECK(placed == (k >= static_cast<int>(Kind::ObjectWindowFill) && kind != Kind::SunBeam));
		LightView v;
		v.kind = kind;
		Switches s;
		CHECK(!s.Any() && Judge(s, v).why == Why::On && Judge(s, v).brightness == 1.0f);

		v.single = true;
		CHECK(Judge(s, v).Off() == (kind != Kind::StatusGlow && kind != Kind::EquipmentGlow && kind != Kind::SunBeam));
		v.projected = true;
		CHECK(!Judge(s, v).Off());
		v = {};
		v.kind = kind;

		s.noSourceOff = true;
		CHECK(Judge(s, v).Off() == (kind == Kind::NoSource));
		s.skyFillOff = true;
		CHECK(Judge(s, v).Off() == (kind == Kind::NoSource || kind == Kind::SkyFill));
		v.projected = true;
		CHECK(!Judge(s, v).Off());
		v.projected = false;
		s = {};

		// A place's rule takes its own kind only.
		s.scenes.push_back({ { "a.esp", 9 }, kind, "" });
		v.sceneKindsOff = s.KindsOff({ "a.esp", 9 });
		CHECK(Judge(s, v).Off() == placed);
		for (int other = 0; other < static_cast<int>(Kind::Count); ++other) {
			LightView w = v;
			w.kind = static_cast<Kind>(other);
			CHECK(Judge(s, w).Off() == (placed && other == k));
		}
		s = {};
		v.sceneKindsOff = 0;

		s.noSourceBrightness = 0.25f;
		s.statusBrightness = 0.5f;
		const float expected = kind == Kind::NoSource ? 0.25f : kind == Kind::StatusGlow || kind == Kind::EquipmentGlow ? 0.5f : 1.0f;
		CHECK(Judge(s, v).brightness == expected);
		v.projected = true;  // the brightness takes these too
		CHECK(Judge(s, v).brightness == expected);
		s = {};

		s.regularFalloffOff = true;
		CHECK(Judge(s, v).Off());
		v.inverseSquare = true;
		CHECK(!Judge(s, v).Off());
		s.inverseSquareOff = true;
		CHECK(Judge(s, v).Off());
		v.pointLight = false;
		CHECK(!Judge(s, v).Off());
	}
	// Undecided: waits only for a rule that could take it.
	LightView v;
	v.undecided = true;
	Switches s;
	CHECK(Judge(s, v).why == Why::On);
	s.noSourceBrightness = 0.5f;
	CHECK(Judge(s, v).why == Why::On);
	v.sceneKindsOff = Switches::Bit(Kind::SkyFill);
	CHECK(Judge(s, v).why == Why::Waiting && !Judge(s, v).Off());
	v.sceneKindsOff = 0;
	s.skyFillOff = true;
	CHECK(Judge(s, v).why == Why::Waiting);
	v.projected = true;
	CHECK(Judge(s, v).why == Why::On);
	v.projected = false;
	v.single = true;  // listed by itself: needs no kind
	CHECK(Judge(s, v).why == Why::Single);
}

static void TestFade()
{
	const Verdict on{}, off{ Why::Single, 0.0f }, dim{ Why::On, 0.3f }, wait{ Why::Waiting, 1.0f };
	const float dt = 1.0f / 60.0f;
	Fade f;
	CHECK(f.Value() == 1.0f && f.Step(on, true, dt) == 1.0f && f.Step(on, false, dt) == 1.0f);
	// Off: down without a step up, exactly 0 after half a second; the same upwards.
	float last = 1.0f;
	int frames = 0;
	while (f.Step(off, false, dt) > 0.0f && frames < 1000) {
		CHECK(f.Value() < last);
		last = f.Value();
		++frames;
	}
	CHECK(f.Value() == 0.0f && frames >= 28 && frames <= 31);
	for (frames = 0; f.Step(on, false, dt) < 1.0f && frames < 1000; ++frames) {}
	CHECK(f.Value() == 1.0f && frames >= 28 && frames <= 31);
	for (int i = 0; i < 100; ++i)
		f.Step(dim, false, dt);
	CHECK(f.Value() == 0.3f);
	// A light that comes while it is off is dark in its first frame.
	Fade g;
	CHECK(g.Step(off, true, dt) == 0.0f);
	CHECK(Fade{}.Step(dim, true, dt) == 0.3f);
	// Waiting for its kind: dark, then either stays dark or fades in; at most kWaitSeconds.
	Fade h;
	CHECK(h.Step(wait, true, dt) == 0.0f && h.Step(wait, false, dt) == 0.0f && h.Step(off, false, dt) == 0.0f && !h.GaveUp());
	Fade i;
	i.Step(wait, true, dt);
	CHECK(i.Step(on, false, dt) > 0.0f && i.Step(on, false, dt) < 0.1f);
	CHECK(i.Step(wait, false, dt) > 0.0f);  // undecided again: no longer held
	Fade j;
	j.Step(wait, true, dt);
	float dark = 0.0f;
	while (j.Step(wait, false, dt) == 0.0f && dark < 10.0f)
		dark += dt;
	CHECK(j.GaveUp() && dark <= Fade::kWaitSeconds + dt);
	// A light that was lit when the rule came is not put out for want of its kind.
	Fade k;
	CHECK(k.Step(wait, false, dt) == 1.0f && k.Step(wait, false, dt) == 1.0f);
}

static void TestNothing()
{
	const Switches s;
	CHECK(!s.Any() && !s.NeedsKinds() && !s.KindRules());
	for (int k = 0; k < static_cast<int>(Kind::Count); ++k)
		for (int bits = 0; bits < 16; ++bits) {
			const LightView v{ static_cast<Kind>(k), (bits & 1) != 0, (bits & 2) != 0, (bits & 4) != 0, (bits & 8) != 0, false, 0 };
			Fade f;
			for (int n = 0; n < 4; ++n)
				CHECK(f.Step(Judge(s, v), n == 0, 0.016f * n) == 1.0f);
		}
}

static std::vector<std::string> Split(const std::string& a_line)
{
	std::vector<std::string> out;
	std::stringstream stream(a_line);
	for (std::string cell; std::getline(stream, cell, '\t');)
		out.push_back(cell);
	return out;
}

static void CountKinds(const char* a_path)
{
	std::ifstream file(a_path);
	std::map<std::string, std::map<std::string, int>> counts;
	int lines = 0, unknown = 0, sky = 0;
	for (std::string line; std::getline(file, line); ++lines) {
		const auto c = Split(line);
		const auto number = [&](int i) { return std::stof(c[i]); };
		const auto flag = [&](int i) { return number(i) != 0.0f; };
		Facts f;
		f.readable = f.owner = true;
		f.bodyless = c[0] == "B";
		f.projected = flag(2);
		f.spot = flag(3);
		f.radius = number(4);
		f.interior = flag(5);
		f.followsSky = flag(6);
		f.around = { true, number(7), number(8), number(9), number(10) };
		f.objectKnown = true;
		f.objectFlame = flag(11);
		f.objectPane = flag(12);
		f.paneDistance = number(13);
		const Kind kind = Decide(f);
		unknown += kind == Kind::Unknown ? 1 : 0;
		sky += f.bodyless && !f.followsSky && c.size() > 14 && c[14] == "1" ? 1 : 0;
		++counts[(f.bodyless ? "placed alone" : "on an object, " + c[1]) + (f.projected ? ", shadow map" : "")][KeyOf(kind)];
	}
	std::printf("%d lights, %d without a kind; %d take their colour from another light, not from the sky\n", lines, unknown, sky);
	for (const auto& [group, kinds] : counts) {
		std::printf("  %s:", group.c_str());
		for (const auto& [kind, n] : kinds)
			std::printf(" %s=%d", kind.c_str(), n);
		std::printf("\n");
	}
	CHECK(lines > 0 && unknown == 0);
}

static void MatchIdentities(const char* a_path)
{
	std::ifstream file(a_path);
	struct Light
	{
		Identity identity;
		std::string ligh;
	};
	std::map<std::string, std::map<std::string, std::vector<Light>>> places;
	int lines = 0;
	for (std::string line; std::getline(file, line); ++lines) {
		const auto c = Split(line);
		const auto id = static_cast<std::uint32_t>(std::stoul(c[2], nullptr, 16));
		// The day's load order: another index for the plugin must give the same identity.
		const std::uint32_t moved = (id >> 24) == 0xFEu ? (id ^ 0x00123000u) : (id ^ 0x05000000u);
		CHECK(LocalId(id) == LocalId(moved));
		places[c[0]][c[1]].push_back({ { { LowerCase(c[3]), LocalId(moved) }, c[4] }, c[5] });
	}
	CHECK(lines > 0);
	int same = 0;
	for (const auto& [place, captures] : places) {
		const auto& first = captures.begin()->second;
		Switches s;
		for (const auto& light : first)
			s.lights.push_back({ light.identity, {}, "", light.ligh, Kind::Unknown });
		for (const auto& [day, lights] : captures) {
			std::set<Identity> unique;
			for (const auto& light : lights)
				unique.insert(light.identity);
			CHECK(unique.size() == lights.size());
		}
		const auto& last = captures.rbegin()->second;
		int found = 0;
		for (const auto& light : last)
			found += s.Lists(light.identity) ? 1 : 0;
		std::printf("  %s: %d lights on %s, %d on %s, %d of them listed\n", place.c_str(), static_cast<int>(first.size()), captures.begin()->first.c_str(),
			static_cast<int>(last.size()), captures.rbegin()->first.c_str(), found);
		if (place.find("BluePalace") == std::string::npos) {
			CHECK(found == static_cast<int>(first.size()) && first.size() == last.size());
			same += found;
		} else {
			// Another lighting mod: what is still found is the same reference with the same node, nothing else is off.
			for (const auto& light : last)
				if (s.Lists(light.identity))
					CHECK(std::count_if(first.begin(), first.end(), [&](const Light& a) { return a.identity == light.identity; }) == 1);
			CHECK(found <= 10);
		}
	}
	std::printf("  %d lights found again in the places whose mods did not change\n", same);
	CHECK(same == 234);
}

int main(int argc, char** argv)
{
	TestDecide();
	TestActor();
	TestSurfaces();
	TestIdentity();
	TestJudge();
	TestFade();
	TestNothing();
	if (argc > 2) {
		CountKinds(argv[1]);
		MatchIdentities(argv[2]);
	}
	std::printf("%d checks, %d failed\n", g_checks, g_failed);
	return g_failed ? 1 : 0;
}
