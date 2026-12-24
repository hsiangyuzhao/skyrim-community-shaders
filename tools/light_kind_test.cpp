// Offline proof of src/Utils/LightKind.h, LightSources.h, LightSwitch.h and LightSwitchFile.h. No game, no device.
//  A  every rule of Decide, the order of the rules, what is Unknown and when
//  B  an actor's light is a status glow only on proof
//  C  which surface counts as a flame, a glow, window glass
//  D  identity: load order, light plugins, another node, names in another code page; what is said about a light of the list
//  E  Judge: every kind x single / place / whole game / brightness / editor / shadow map
//  F  the fade: exact at rest, never dark then lit, the longest wait
//  G  with no rule nothing is touched: the factor is exactly 1 and a list keeps every entry
//  H  the things around a light: persistent, switched on later, 3D that comes late, blinking, moved, gone
//  I  the settings: written and read back the same, odd content, what counts as not saved
// With three files (refout\tmp\lightsources\half1: facts.tsv ident.tsv around.tsv) also:
//  J  every light indoors of the load order gets one kind; the counts per kind
//  K  the captured lights: no two with one identity, the same ones found again on another day, and what another lighting mod leaves
//  L  every light of the load order that stands alone, with what is near it: right with persistent and with later things, listed in around-list.txt
// Build (x64 Native Tools prompt, in the repo): cl /std:c++20 /EHsc /O2 /W4 /WX /nologo /I src /external:I build\ALL\vcpkg_installed\x64-windows-static-md\include /external:W0 tools\light_kind_test.cpp && light_kind_test.exe
#include "Utils/LightSources.h"
#include "Utils/LightSwitchFile.h"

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
	f.interior = true;  // indoors, too far from the glass: not the glow of a window seen from outside
	f.paneDistance = 300.0f;
	CHECK(Decide(f) == Kind::OtherEmitter);
	f.interior = false;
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
	f.around.glow = f.around.lit = 1.0f;  // a flame that carries a light, or stands by something that glows, is a flame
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

static void TestNames()
{
	using Names = std::vector<std::string_view>;
	CHECK(NodeFrom(Names{ "LP_Light[a|b]#3", "LP_Node", "Root" }, false) == "LP_Light[a|b]#3");
	CHECK(NodeFrom(Names{ "PtLight", "LP_Node[x]#1", "Root" }, false) == "LP_Node[x]#1");
	CHECK(NodeFrom(Names{ "PtLight", "Root" }, true) == "placed");
	CHECK(NodeFrom(Names{ "LP_Light[a|b]#3", "Root" }, true) == "LP_Light[a|b]#3");
	CHECK(NodeFrom(Names{ "PtLight", "", "Root" }, false) == "PtLight<<Root");
	CHECK(NodeFrom(Names{}, false).empty());
	// Chinese, an apostrophe of the Windows code page, a cut character, an overlong one, a surrogate.
	CHECK(Savable("\xE4\xB8\xAD\xE6\x96\x87.esp") == "\xE4\xB8\xAD\xE6\x96\x87.esp" && Savable("\xF0\x9F\x94\xA5") == "\xF0\x9F\x94\xA5");
	CHECK(Savable("a\x92z") == "a<92>z" && Savable("\xE4\xB8") == "<e4><b8>" && Savable("\xC0\xAF") == "<c0><af>" && Savable("\xED\xA0\x80") == "<ed><a0><80>");
	CHECK(RecordFrom("\xD6\xD0\xCE\xC4.ESP", 0x05000012u) == (Record{ "<d6><d0><ce><c4>.esp", 0x12 }));
	CHECK(PluginKey("\xD6\xD0\xCE\xC4.ESP") == RecordFrom("\xD6\xD0\xCE\xC4.ESP", 1).plugin && PluginKey(PluginKey("\xD6\xD0")) == PluginKey("\xD6\xD0"));
	CHECK(RecordFrom("A.esp", 0xFF000012u).Empty() && RecordFrom("", 0x12u).Empty() && RecordFrom("A.esl", 0xFE012345u) == (Record{ "a.esl", 0x345 }));
}

static void TestStates()
{
	for (int bits = 0; bits < 128; ++bits) {
		const OffFacts f{ (bits & 64) == 0, (bits & 1) != 0, (bits & 2) != 0, (bits & 4) != 0, (bits & 8) != 0, (bits & 16) != 0, (bits & 32) != 0 };
		const auto state = StateFrom(f);
		// Nothing is said that the facts do not prove.
		CHECK((state == OffState::NotWorking) == !f.working);
		CHECK((state == OffState::Off) == (f.working && f.lightHere && !f.projected));
		CHECK((state == OffState::Projected) == (f.working && f.lightHere && f.projected));
		if (state == OffState::PluginOff)
			CHECK(!f.pluginActive);
		if (state == OffState::NotFound)
			CHECK(f.pluginActive && (f.objectLoaded || (f.insideItsPlace && !f.objectExists)));
	}
	OffFacts f;
	f.pluginActive = true;
	CHECK(StateFrom(f) == OffState::NotNearby);  // the same world space, far away: its cell is not loaded
	f.objectExists = true;
	CHECK(StateFrom(f) == OffState::NotNearby);
	f.objectLoaded = true;
	CHECK(StateFrom(f) == OffState::NotFound);
	f.pluginActive = false;
	CHECK(StateFrom(f) == OffState::PluginOff);
}

static Switches Everything()
{
	Switches s;
	s.lights.push_back({ { { "a.esp", 1 }, "LP_Light[x|y]#0" }, { "skyrim.esm", 7 }, "Hall", "Candle", Kind::FlameFixture });
	s.lights.push_back({ { RecordFrom("\xD6\xD0.esp", 2), "placed" }, {}, Savable("S\x92s"), "", Kind::NoSource });
	s.scenes.push_back({ { "skyrim.esm", 7 }, Kind::SkyFill, "Hall" });
	s.noSourceOff = true;
	s.skyFillOff = true;
	s.noSourceBrightness = 0.25f;
	s.statusBrightness = 1.5f;
	return s;
}
static nlohmann::json Written(const Switches& s)
{
	nlohmann::json j = nlohmann::json::object();
	WriteSwitches(s, j);
	return j;
}

static void TestFile()
{
	using nlohmann::json;
	const Switches all = Everything();
	json section = { { "lampFalloff", 1.0 }, { "capNearLamps", true } };
	WriteSwitches(all, section);
	CHECK(section["lampFalloff"] == 1.0 && section["capNearLamps"] == true && section.size() == 5);  // the old settings stay
	const json parsed = json::parse(section.dump(1));  // strict: throws on anything that is not UTF-8
	Switches back;
	ReadSwitches(parsed, back);
	CHECK(Written(back) == Written(all) && back.lights.size() == 2 && back.scenes.size() == 1 && back.Lists(all.lights[1].light));
	CHECK(back.noSourceOff && back.skyFillOff && back.noSourceBrightness == 0.25f && back.statusBrightness == 1.5f);
	for (int k = 0; k < static_cast<int>(Kind::Count); ++k)
		CHECK(FromKey(KeyOf(static_cast<Kind>(k))) == static_cast<Kind>(k));

	// A section from before the list: what is set stays, and counts as not saved.
	const json before = { { "lampFalloff", 1.0 } };
	Switches kept = all;
	ReadSwitches(before, kept);
	CHECK(Written(kept) == Written(all) && Unsaved(kept, before) && Unsaved(kept, json()));
	CHECK(!Unsaved(Switches{}, before) && !Unsaved(Switches{}, json()) && !Unsaved(all, section));
	for (int change = 0; change < 6; ++change) {
		Switches s = all;
		change == 0 ? s.lights.pop_back() : change == 1 ? s.scenes.clear() : change == 2 ? void(s.noSourceOff = false) : change == 3 ? void(s.skyFillOff = false) : change == 4 ? void(s.noSourceBrightness = 1.0f) : void(s.statusBrightness = 1.0f);
		CHECK(Unsaved(s, section) && !Unsaved(s, Written(s)));
	}
	// The editor's switches are not saved and ask for nothing.
	Switches editor = all;
	editor.regularFalloffOff = editor.inverseSquareOff = true;
	CHECK(!Unsaved(editor, section));

	// Odd content: skipped, never thrown.
	for (const char* text : { "null", "[]", "3", R"({"Lights Turned Off": 5})", R"({"Lights Turned Off": {"lights": {}, "places": 3, "noSourceEverywhere": "yes"}})",
			 R"({"Lights Turned Off": {"lights": [1, {}, {"plugin": 5, "id": "x"}, {"plugin": "a.esp", "id": -4}], "places": [{"plugin": "a.esp", "id": 1, "kind": "StatusGlow"}, {"kind": "SkyFill"}]}})",
			 R"({"Lights Without a Source Brightness": "bright", "Status Glow Brightness": 1e99})" }) {
		Switches s;
		ReadSwitches(json::parse(text), s);
		CHECK(s.lights.size() <= 1 && s.scenes.empty() && !s.noSourceOff && s.noSourceBrightness == 1.0f && s.statusBrightness >= 0.0f && s.statusBrightness <= kMaxBrightness);
	}
	Switches twice;
	ReadSwitches(json::parse(R"({"Lights Turned Off": {"lights": [{"plugin": "A.esp", "id": 1, "node": "placed"}, {"plugin": "a.ESP", "id": 1, "node": "placed"}]}})"), twice);
	CHECK(twice.lights.size() == 1);
}

static void TestSources()
{
	using State = SourceTable::State;
	const float here[3] = { 0, 0, 0 }, far[3] = { 5000, 0, 0 };
	const auto at = [](Source::Type a_type, float x) { return Source{ a_type, { x, 0, 0 }, 0.0f }; };
	const Source flame = at(Source::Type::Flame, 50);
	const auto answer = [&](const SourceTable& t, double since, double now) {
		Facts f = Placed();
		f.around = t.Around(here, since, now);
		return Decide(f);
	};
	SourceTable t;
	double now = 10.0;
	const auto round = [&](auto&& a_notes) {
		now += 1.0;
		t.BeginRound(now);
		a_notes();
		t.EndRound();
	};
	const auto lit = [&] { t.Note(1, State::Here, here, { &flame, 1 }); };
	CHECK(answer(t, now, now) == Kind::Unknown);
	round(lit);
	CHECK(answer(t, now - 1.0, now) == Kind::FlameCompanion);
	CHECK(answer(t, now + 0.5, now + 0.5) == Kind::Unknown);  // a light that came after the round began
	const auto revision = t.Revision();
	round(lit);
	CHECK(t.Revision() == revision);  // nothing new: nobody is asked again
	// A round that is not over yet answers from the one before.
	t.BeginRound(now + 0.1);
	CHECK(answer(t, now - 1.0, now) == Kind::FlameCompanion);
	lit();
	t.EndRound();
	// Blinks for one round; then gone for good (switched off, put out, unloaded: all the same).
	for (const auto gone : { 0, 1, 2 }) {
		const auto miss = [&] {
			if (gone == 0)
				t.Note(1, State::Nothing, here);
			if (gone == 1)
				t.Note(1, State::Here, here);
		};
		round(miss);
		CHECK(answer(t, 0.0, now) == Kind::FlameCompanion);
		round(lit);
		round(miss);
		CHECK(answer(t, 0.0, now) == Kind::FlameCompanion);
		const auto last = t.Revision();
		round(miss);
		CHECK(answer(t, 0.0, now) == Kind::NoSource && t.Revision() != last);
		round(lit);  // switched on while the player is there: at once
		CHECK(answer(t, 0.0, now) == Kind::FlameCompanion);
	}
	// Moved away, moved back.
	const Source away = at(Source::Type::Flame, 5000);
	round([&] { t.Note(1, State::Here, far, { &away, 1 }); });
	CHECK(answer(t, 0.0, now) == Kind::NoSource);
	round(lit);
	CHECK(answer(t, 0.0, now) == Kind::FlameCompanion);
	// Its 3D is still to come: no answer near it, for so long at most.
	{
		const auto last = t.Revision();
		t.Clear();
		CHECK(t.Revision() > last && !t.Around(here, 0.0, now).known);  // an answer from before the loading screen is not current
	}
	round([&] {
		t.Note(2, State::Waiting, here);
		t.Note(3, State::Waiting, far);
	});
	CHECK(answer(t, now, now) == Kind::Unknown);
	{
		Facts f = Placed();
		f.around = t.Around({ 2000, 0, 0 }, now, now);
		CHECK(Decide(f) == Kind::NoSource);
	}
	const double began = now;
	round([&] {
		t.Note(2, State::Waiting, here);
	});
	CHECK(answer(t, began, began + SourceTable::kGiveUpSeconds - 0.1) == Kind::Unknown);
	CHECK(answer(t, began, began + SourceTable::kGiveUpSeconds + 0.1) == Kind::NoSource);
	round([&] { t.Note(2, State::Here, here, { &flame, 1 }); });
	CHECK(answer(t, 0.0, now) == Kind::FlameCompanion);
	// A light on an object that does not shine itself; the object stays, whatever the game's light list says.
	t.Clear();
	round([&] { t.Note(4, State::Here, here); });
	CHECK(answer(t, 0.0, now) == Kind::NoSource);
	const int one = 0, two = 0;
	t.NoteLit(4, &one, { 30, 0, 0 });
	t.NoteLit(4, &one, { 38, 0, 0 });  // it flickers
	t.NoteLit(4, &two, { 34, 0, 0 });  // the game made it anew
	CHECK(answer(t, 0.0, now) == Kind::GlowCompanion && t.GetSize().sources == 1);
	for (int i = 0; i < 5; ++i)
		round([&] { t.Note(4, State::Here, here); });
	CHECK(answer(t, 0.0, now) == Kind::GlowCompanion);
	// It is carried around: one light in one place, and two lights are two.
	for (int i = 0; i < 100; ++i)
		t.NoteLit(4, &two, { 40.0f * i, 0, 0 });
	CHECK(t.GetSize().sources == 1 && answer(t, 0.0, now) == Kind::NoSource);
	t.NoteLit(4, &two, { 30, 0, 0 });
	t.NoteLit(4, &one, { 130, 0, 0 });
	CHECK(t.GetSize().sources == 2 && answer(t, 0.0, now) == Kind::GlowCompanion);
	std::vector<int> many(100);
	for (int i = 0; i < 100; ++i)
		t.NoteLit(4, &many[i], { 40.0f * i, 0, 0 });
	CHECK(t.GetSize().sources <= 32);
	round([&] { t.Note(4, State::Nothing, here); });
	round([&] { t.Note(4, State::Nothing, here); });
	CHECK(answer(t, 0.0, now) == Kind::NoSource && t.GetSize().references == 0);
}

/// The page's distances go further than the rule, and the rule does not follow them.
static void TestShown()
{
	const float here[3] = { 0, 0, 0 };
	for (const float x : { 0.0f, 150.0f, 200.0f, 200.5f, 250.0f, 320.0f, 1000.0f, 1024.0f, 1030.0f }) {
		SourceTable t;
		CHECK(!t.Nearest(here).known);
		const Source flame{ Source::Type::Flame, { x, 0, 0 }, 0.0f }, glow{ Source::Type::Glow, { 0, x + 60.0f, 0 }, 50.0f };
		t.BeginRound(1.0);
		t.Note(1, SourceTable::State::Here, here, { &flame, 1 });
		t.Note(2, SourceTable::State::Here, here, { &glow, 1 });
		t.EndRound();
		const auto shown = t.Nearest(here);
		CHECK(shown.known && shown.flame == (x <= SourceTable::kShownReach ? x : -1.0f) && shown.lit == -1.0f && shown.pane == -1.0f);
		CHECK(shown.glow == (x + 10.0f <= SourceTable::kShownReach ? x + 10.0f : -1.0f));
		Facts f = Placed();
		f.around = t.Around(here, 1.0, 1.0);
		CHECK(f.around.flame == (x <= kSourceReach ? x : -1.0f));
		CHECK(Decide(f) == (x <= kSourceReach ? Kind::FlameCompanion : Kind::NoSource));
	}
}

static void TestAnew()
{
	const int a = 0, b = 0;
	const Sighting before{ &a, &a, &a, 10 };
	const auto now = [&](const void* a_light, const void* a_owner, const void* a_parent, std::uint32_t a_frame) { return Sighting{ a_light, a_owner, a_parent, a_frame }; };
	for (const bool alone : { false, true }) {
		CHECK(!Anew(before, before, alone) && !Anew(before, now(&a, &a, &a, 11), alone));
		CHECK(Anew(before, now(&b, &a, &a, 11), alone) && Anew(before, now(&a, &b, &a, 11), alone) && Anew(before, now(&a, nullptr, &a, 11), alone));
		CHECK(Anew(Sighting{}, before, alone));
	}
	CHECK(Anew(before, now(&a, &a, &a, 12), false) && Anew(before, now(&a, &a, &b, 11), false));  // the next spell in the memory of the last one
	CHECK(!Anew(before, now(&a, &a, &a, 500), true) && !Anew(before, now(&a, &a, &b, 11), true));
	CHECK(!Anew({ &a, &a, &a, UINT32_MAX }, now(&a, &a, &a, 0), false));

	for (const Kind kind : { Kind::LightSpell, Kind::CastingHand, Kind::HeldLight, Kind::EquipmentGlow }) {
		CHECK(!Overrules(Kind::Unknown, kind) && !Overrules(Kind::StatusGlow, kind));  // a torch does not become a status glow while it goes out
		CHECK(Overrules(kind, Kind::StatusGlow) && Overrules(kind, Kind::Unknown) && Overrules(kind, Kind::HeldLight));
	}
	CHECK(Overrules(Kind::StatusGlow, Kind::Unknown) && !Overrules(Kind::Unknown, Kind::StatusGlow));
}

static void TestTurnAllOn()
{
	Switches s = Everything();
	s.noSourceBrightness = 0.0f;
	s.statusBrightness = 0.5f;
	s.TurnAllOn();
	CHECK(s.lights.empty() && s.scenes.empty() && !s.noSourceOff && !s.skyFillOff && s.noSourceBrightness == 1.0f && s.statusBrightness == 0.5f);
	for (int k = 0; k < static_cast<int>(Kind::Count); ++k) {
		LightView v;
		v.kind = static_cast<Kind>(k);
		CHECK(!Judge(s, v).Off() && Judge(s, v).brightness > 0.0f);
	}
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
	CHECK(s.NeedsKinds() && s.Any() && !s.KindRules());
	{
		Switches status;
		status.statusBrightness = 0.5f;
		CHECK(status.NeedsKinds() && status.Any() && !status.KindRules());
	}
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

static std::vector<std::string> Split(const std::string& a_line, char a_by = '\t')
{
	std::vector<std::string> out;
	std::stringstream stream(a_line);
	for (std::string cell; std::getline(stream, cell, a_by);)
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
	const auto count = [&](const char* a_group, Kind a_kind) { return counts[a_group][KeyOf(a_kind)]; };
	CHECK(count("on an object, other", Kind::FlameFixture) + count("on an object, other, shadow map", Kind::FlameFixture) + count("on an object, other", Kind::ObjectWindowFill) == 31703);
	CHECK(count("on an object, other", Kind::OtherEmitter) == 15981 && count("on an object, window", Kind::ObjectWindowFill) == 1689);
	CHECK(count("placed alone", Kind::FlameCompanion) == 3319 && count("placed alone", Kind::GlowCompanion) == 1662 && count("placed alone", Kind::WindowFill) == 127);
	CHECK(count("placed alone", Kind::SkyFill) == 734 && count("placed alone", Kind::NoSource) == 3147);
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
		const auto chain = Split(c[4].substr(2), '\x1f');
		const std::vector<std::string_view> names(chain.begin(), chain.end());
		places[c[0]][c[1]].push_back({ { RecordFrom(c[3], moved), NodeFrom(names, c[4][0] == '1') }, c[5] });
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
		// From the 24th on other lighting mods were in use.
		const auto changed = captures.lower_bound("20261224");
		for (auto it = changed; it != captures.end(); ++it) {
			int kept = 0;
			for (const auto& light : it->second)
				if (s.Lists(light.identity)) {
					++kept;
					// Still found: the same reference with the same node, one light and no other.
					CHECK(std::count_if(first.begin(), first.end(), [&](const Light& a) { return a.identity == light.identity; }) == 1);
				}
			std::printf("  %s, other lighting mods, %s: %d of %d lights answer to the list\n", place.c_str(), it->first.c_str(), kept, static_cast<int>(it->second.size()));
			CHECK(kept < static_cast<int>(first.size()) / 2);
		}
		const auto& last = std::prev(changed)->second;
		int found = 0;
		for (const auto& light : last)
			found += s.Lists(light.identity) ? 1 : 0;
		std::printf("  %s: %d lights on %s, %d on %s, %d of them listed\n", place.c_str(), static_cast<int>(first.size()), captures.begin()->first.c_str(),
			static_cast<int>(last.size()), std::prev(changed)->first.c_str(), found);
		CHECK(found == static_cast<int>(first.size()) && first.size() == last.size());
		same += found;
	}
	std::printf("  %d lights found again in the places whose mods did not change\n", same);
	CHECK(same == 234 + 120);  // the four places of the contract, and the Blue Palace before its mods changed
}

static void StandAlone(const char* a_path, const char* a_list)
{
	struct Near
	{
		std::uint32_t id;
		bool persistent, disabled, conditional;
		Source source;
		std::string model;
	};
	std::ifstream file(a_path);
	std::ofstream list(a_list);
	std::vector<std::string> light;
	std::vector<Near> near_;
	int lights = 0, outside = 0, persistentOnly = 0, skyWindow = 0, laterOnly = 0;
	const auto kindOf = [&](const SourceTable& t, double now) {
		Facts f = Placed();
		f.interior = light[2] == "int";
		f.followsSky = light[7] == "1";
		f.around = t.Around({ std::stof(light[4]), std::stof(light[5]), std::stof(light[6]) }, 0.0, now);
		return Decide(f);
	};
	const auto show = [&](SourceTable& t, double now, auto&& a_skip, auto&& a_off) {
		std::map<std::uint32_t, std::vector<Source>> objects;
		std::map<std::uint32_t, bool> off;
		for (const auto& n : near_)
			if (!a_skip(n)) {
				objects[n.id].push_back(n.source);
				off[n.id] = a_off(n);
			}
		t.BeginRound(now);
		for (const auto& [id, sources] : objects)
			off[id] ? t.Note(id, SourceTable::State::Nothing, sources[0].position) : t.Note(id, SourceTable::State::Here, sources[0].position, sources);
		t.EndRound();
	};
	// The answer straight from the distances: what the table must come to.
	const auto truth = [&](auto&& a_counts) {
		Facts f = Placed();
		f.interior = light[2] == "int";
		f.followsSky = light[7] == "1";
		for (const auto& n : near_)
			if (a_counts(n))
				Consider({ std::stof(light[4]), std::stof(light[5]), std::stof(light[6]) }, n.source, f.around);
		return Decide(f);
	};
	const auto finish = [&] {
		if (light.empty())
			return;
		++lights;
		outside += light[2] == "ext" ? 1 : 0;
		const auto none = [](const Near&) { return false; };
		const auto later = [](const Near& n) { return n.disabled || n.conditional; };
		SourceTable t;
		show(t, 1.0, none, later);
		const Kind arrival = kindOf(t, 1.0);
		CHECK(arrival == truth([](const Near& n) { return !n.disabled && !n.conditional; }));
		show(t, 2.0, none, none);  // everything is switched on while the player is there
		const Kind on = kindOf(t, 2.0);
		CHECK(on == truth([](const Near&) { return true; }));
		show(t, 3.0, none, later);  // and off again
		show(t, 4.0, none, later);
		CHECK(kindOf(t, 4.0) == arrival);
		const Kind grid = truth([](const Near& n) { return !n.persistent && !n.disabled && !n.conditional; });
		const auto print = [&](const char* a_what, Kind a_from, Kind a_to) {
			list << a_what << '\t' << light[1] << '\t' << light[8] << '\t' << light[3] << '\t' << KeyOf(a_from) << " -> " << KeyOf(a_to) << '\t';
			for (const auto& n : near_)
				list << n.model << (n.persistent ? " persistent" : "") << (n.disabled ? " off at first" : "") << (n.conditional ? " conditional" : "") << "; ";
			list << '\n';
		};
		if (light[2] == "ext" && grid != arrival) {
			(grid == Kind::SkyFill ? skyWindow : persistentOnly)++;
			print("persistent", grid, arrival);
			CHECK(arrival != Kind::NoSource);
		}
		if (arrival != on) {
			++laterOnly;
			print("later", arrival, on);
			CHECK(on != Kind::NoSource);
		}
		light.clear();
		near_.clear();
	};
	std::map<std::string, std::uint32_t> ids;
	for (std::string line; std::getline(file, line);) {
		auto c = Split(line);
		if (c[0] == "L") {
			finish();
			light = c;
			continue;
		}
		const auto type = c[5] == "F" ? Source::Type::Flame : c[5] == "G" ? Source::Type::Glow : c[5] == "P" ? Source::Type::Pane : Source::Type::Lit;
		const auto id = ids.try_emplace(c[1], static_cast<std::uint32_t>(ids.size() + 1)).first->second;
		near_.push_back({ id, c[2] == "1", c[3] == "1", c[4] == "1", { type, { std::stof(c[6]), std::stof(c[7]), std::stof(c[8]) }, std::stof(c[9]) }, c[10] });
	}
	finish();
	std::printf("  %d lights that stand alone, %d of them outdoors; judged by the cells of the grid only, %d would lack their flame or glow and %d their window; %d change when something near them is switched on\n",
		lights, outside, persistentOnly, skyWindow, laterOnly);
	CHECK(lights > 5000 && persistentOnly > 0 && laterOnly > 0);
}

int main(int argc, char** argv)
{
	TestDecide();
	TestActor();
	TestSurfaces();
	TestIdentity();
	TestNames();
	TestStates();
	TestFile();
	TestSources();
	TestShown();
	TestAnew();
	TestTurnAllOn();
	TestJudge();
	TestFade();
	TestNothing();
	if (argc > 2) {
		CountKinds(argv[1]);
		MatchIdentities(argv[2]);
	}
	if (argc > 4)
		StandAlone(argv[3], argv[4]);
	std::printf("%d checks, %d failed\n", g_checks, g_failed);
	return g_failed ? 1 : 0;
}
