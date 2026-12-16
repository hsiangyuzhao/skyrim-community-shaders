// (54i) The Selector Mirror Check end to end, offline: the plugin's SelectorEngine.cpp, PointLights.cpp (live), LegacyPointLights.cpp (frozen) and
// SelectorMirror.cpp, unchanged, on a fake engine. 3000 frames; on most of them the "engine" changes lights between the live selection and the
// mirror's (fade steps, moves, a light going out), as in the 54g recording.
//   test.exe             expects: no differing frame, engine changes counted, no value missing from the feed
//   test.exe --differs   expects at least one differing frame (run.sh: a mutated live selector; the feed taken out)
#include "Features/RayTracing/PointLights.h"
#include "Features/RayTracing/SelectorInput.h"
#include "Features/RayTracing/SelectorMirror.h"
#include "Features/RayTracing/LightRec.h"
#include "Utils/LightCensus.h"
#include "Features/LightLimitFix.h"
#include "Utils/LightRegistry.h"

#include <random>

bool g_printLog = false;
static std::int64_t g_now = 1000;
BOOL TestQpc(LARGE_INTEGER* a_c) { a_c->QuadPart = g_now += 7; return TRUE; }
BOOL TestQpf(LARGE_INTEGER* a_f) { a_f->QuadPart = 10'000'000; return TRUE; }
static RE::ShadowSceneNode g_node;
static FakeSmState g_sm{ { &g_node } };
FakeSmState* globals::game::smState = &g_sm;
static bool g_keepSlotless = false;
bool LightLimitFix::KeepSlotlessLitActive() { return g_keepSlotless; }
Util::LightRegistry::Registry& Util::LightRegistry::Get() { static Registry r; return r; }

namespace Util::LightCensus
{
	bool PeekCached(RE::BSLight* a_light, ClassEntry* o) { o->niLight = a_light->light.get(); o->category = Category::Fixture; return true; }
	bool ClassifyCached(RE::BSLight*, float, std::uint32_t, std::uint32_t&, Category& o_c, Traits* o_t, bool*)
	{
		o_c = Category::Fixture;
		if (o_t)
			*o_t = {};
		return true;
	}
	const char* CategoryName(Category) { return "fixture"; }
	std::uint64_t StableIdOf(RE::BSLight* a_l) { return reinterpret_cast<std::uintptr_t>(a_l); }
	void TrimClassifierCache(std::uint32_t, std::uint32_t) {}
}
namespace RayTracingLightRec
{
	bool Active() { return false; }
	void BeforeSelect(const P::Selector&, const P::Config&, const double*, const float*, const float*, std::uint32_t, P::FrameIn&) {}
	void AfterSelect(const P::Selector&, std::uint32_t, const P::GpuSource*, const P::SelectorAsks&) {}
}

static bool Tied(std::uint32_t a_i) { return a_i >= 81 && a_i < 87; }

int main(int argc, char** argv)
{
	namespace P = RayTracingPointLights;
	const bool wantDiffers = argc > 1 && std::string_view(argv[1]) == "--differs";
	constexpr std::uint32_t kLights = 90;
	RE::NiRTTI_BSMultiBoundNode.base = &RE::NiRTTI_NiNode;
	static RE::TESObjectREFR owner;
	static RE::BSMultiBoundAABB boxes[4];
	static RE::BSMultiBound bounds[4];
	static RE::BSMultiBoundNode rooms[4];
	for (int i = 0; i < 4; ++i) {
		boxes[i].center = { 700.0f * static_cast<float>(i), 0, 0 };
		boxes[i].size = { 900, 2500, 800 };
		bounds[i].data.p = &boxes[i];
		rooms[i].rd.multiBound.p = &bounds[i];
		rooms[i].rtti = &RE::NiRTTI_BSMultiBoundNode;
	}
	static RE::NiLight ni[kLights];
	static RE::BSLight lights[kLights];
	std::mt19937 rng(54);
	const auto unit = [&] { return static_cast<float>(rng() % 100000) / 100000.0f; };
	for (std::uint32_t i = 0; i < kLights; ++i) {
		auto& n = ni[i];
		n.world.translate = { unit() * 2400.0f - 300.0f, unit() * 3000.0f - 1500.0f, unit() * 300.0f };
		n.color = { 1.0f, 0.7f, 0.4f };
		n.fade = 1.0f + 0.1f * static_cast<float>(i % 12);
		n.radius = 350.0f + 40.0f * static_cast<float>(i % 6);
		n.owner = &owner;
		lights[i].light.p = &n;
		if (Tied(i)) {  // rows of three lights of one intensity, 50 units apart (merge distance 64): the seed tie-break decides who joins whom
			n.world.translate = { 500.0f + 900.0f * static_cast<float>((i - 81) / 3), 200.0f + 50.0f * static_cast<float>((i - 81) % 3), 120.0f };
			n.fade = 3.0f;
			n.radius = 600.0f;
		} else if (i % 3 == 0) {
			lights[i].portalStrict = true;
			lights[i].portalGraph = &g_node;
			lights[i].rooms.push_back(reinterpret_cast<RE::BSMultiBoundRoom*>(&rooms[i % 4]));
		}
	}
	P::Selector live;
	P::Config config{};
	config.maxRadius = 8192.0f;
	config.minRadius = 32.0f;
	config.minIntensity = 0.01f;
	config.shadowFade = true;
	config.fadeNoFlash = true;
	config.joinFade = true;
	config.steadySelection = true;
	const double camera[3] = { 0, 0, 100 };
	const float viewProj[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 1e6f, 0, 0, 0, 1e6f };  // everything inside
	const float rect[4] = { -50000, -50000, 50000, 50000 };
	auto& registry = Util::LightRegistry::Get();
	std::uint32_t sourcesMax = 0, tagsMax = 0, insideRoomFrames = 0;
	for (std::uint32_t f = 1; f <= 3000; ++f) {
		g_now += 166667;
		config.interior = (f / 200) % 2 == 1;
		g_keepSlotless = (f / 350) % 2 == 1;
		registry.listOk = f % 977 != 0;
		registry.list.clear();
		for (std::uint32_t i = 0; i < kLights; ++i)
			if (Tied(i) || (f / 60 + i) % 7 != 0) {
				registry.list.push_back(&lights[i]);
				if (i % 11 == 0)
					registry.list.push_back(&lights[i]);  // in both engine lists
			}
		for (std::uint32_t i = 0; i < kLights; ++i)  // the world between two frames
			if (!Tied(i))
				ni[i].fade = std::max(0.0f, ni[i].fade + (unit() - 0.5f) * 0.04f);
		P::GpuSource sources[P::kMaxSources];
		const auto scan = P::SelectOnEngine(live, config, camera, viewProj, rect, f, sources);
		if (f % 5 != 0)  // the engine during the check: the next flicker step, a step of movement, a light that goes out or comes back
			for (int k = 0; k < 6; ++k) {
				const auto i = static_cast<std::uint32_t>(rng() % kLights);
				if (Tied(i))
					continue;
				auto& n = ni[i];
				n.fade = std::max(0.0f, n.fade + (unit() - 0.5f) * 0.3f);
				n.world.translate.x += 3.0f * (unit() - 0.5f);
				if (k == 0 && f % 40 == 1)
					n.fade = n.fade > 0.0f ? 0.0f : 1.4f;
			}
		RayTracingSelectorMirror::Run(config, camera, viewProj, rect, f, sources, live, scan);
		sourcesMax = std::max(sourcesMax, live.GetStats().sources);
		tagsMax = std::max(tagsMax, static_cast<std::uint32_t>(live.Tags().size()));
		insideRoomFrames += live.GetStats().cameraInRoom ? 1 : 0;
	}
	const std::string status = RayTracingSelectorMirror::Status();
	const auto differing = RayTracingSelectorMirror::TakeTraceMismatchFrames();
	std::printf("  %s\n  %u differing of 3000; most sources %u, tags %u; camera in a room on %u frames\n", status.c_str(), differing, sourcesMax, tagsMax, insideRoomFrames);
	bool ok = sourcesMax >= 20 && tagsMax >= 40 && insideRoomFrames > 500;  // the run exercised the selection
	ok = ok && status.find("3000 frames compared") != std::string::npos && status.find("not among the gathered") == std::string::npos &&
	     status.find("changed a light during the check on 2") != std::string::npos;  // 2400 frames of changes (some may hit nothing listed)
	ok = ok && (wantDiffers ? differing > 0 : differing == 0);
	std::printf("%s\n", ok ? "PASS" : "FAIL");
	return ok ? 0 : 1;
}
