// carried_light_test: a character with a torch comes near from far away and leaves again, through the plugin's own light selection
// (RayTracingPointLights::Selector, compiled here without the engine) with the settings Steady Light Shadows runs with. Each frame: how strongly the
// torch's traced shadow shows (the strength byte of its source, 0 without a source) and whether the character is in the ray-traced scene. A shadow of the
// character by its own torch shows iff both hold, so it must never appear or vanish while the strength is above 0.
//   Who is in the scene is the plugin's own rule (SceneTable.h InArea and Admit). CARRIED_54Z: the tree has 54z's, written here as Characters::Update had it
//   (in within 2840 units of the camera, out beyond 3200).
// Also: a carried light's strength equals a fixed light's on the same path; the strength moves by at most one fade step a frame.
#include "Features/RayTracing/SelectorGather.h"
#if !defined(CARRIED_54Z)
#	include "Features/RayTracing/SceneTable.h"
#endif

#include <cstdio>

int SelfTestSelector(int, char**) { return 0; }

namespace
{
	namespace P = RayTracingPointLights;
	using Util::LightCensus::Category;
	using Util::LightCensus::ClassEntry;

	alignas(16) std::uint8_t g_arena[4096];
	RE::BSLight* const kLight = reinterpret_cast<RE::BSLight*>(g_arena);
	RE::NiLight* const kNiLight = reinterpret_cast<RE::NiLight*>(g_arena + 1024);
	const void* const kPerson = g_arena + 2048;
	std::int64_t g_now = 0;  // the clock of the run that steps
	std::int64_t Now() { return g_now; }

	struct Source
	{
		double pos[3]{};
		bool carried = true, listed = true, engineShadow = false;
		float presence = 1.0f;
		std::uint32_t serial = 1;

		bool SceneReady() { return true; }
		bool ListLights(std::vector<RE::BSLight*>& o_lights)
		{
			if (listed)
				o_lights.push_back(kLight);
			return true;
		}
		bool KeepSlotlessLit() { return false; }
		std::uint32_t ClassifyBudget(std::uint32_t) { return 0; }
		const void* Player() { return nullptr; }
		bool ReadLight(RE::BSLight*, P::LightRead* o_read)
		{
			o_read->niLight = kNiLight;
			o_read->used = true;
			o_read->owner = carried ? kPerson : nullptr;
			for (int k = 0; k < 3; ++k)
				o_read->pos[k] = static_cast<float>(pos[k]);
			o_read->color[0] = o_read->color[1] = o_read->color[2] = 2.0f;
			o_read->fade = o_read->lodDimmer = 1.0f;
			o_read->radius = 600.0f;
			o_read->invRadius = 1.0f / 600.0f;
			o_read->shadow = engineShadow;
			return true;
		}
		std::uint32_t SerialOf(const RE::BSLight*) { return serial; }
		float PeekPresence(const RE::BSLight*) { return presence; }
		bool PeekCensus(RE::BSLight*, ClassEntry* o_entry)
		{
			o_entry->niLight = kNiLight;
			o_entry->category = carried ? Category::Actor : Category::Fixture;
			return true;
		}
		bool ReadRooms(RE::BSLight*, P::RoomRead*) { return false; }
		bool ReadRoomBox(RE::NiNode*, P::RoomBox*) { return false; }
		void SetHolder(P::Selector&) {}
		void Hooks(P::FrameIn& io_in)
		{
			io_in.classify = nullptr;
			io_in.qpc = &Now;
			io_in.msPerTick = 1e-4;
			io_in.logSpot = nullptr;
			io_in.stableId = nullptr;
		}
		void AskClassify(RE::BSLight*, float, std::uint32_t) {}
		void TrimCensus(std::uint32_t) {}
	};

	struct Run
	{
		P::Selector selector;
		P::SelectorRun run;
		P::Config config;
		Source source;
		std::uint32_t frame = 1;
		std::int64_t clock = 0;
		double camera[3]{};
		float rect = 8192.0f;
		std::vector<std::pair<const void*, std::uint32_t>> owners;

		explicit Run(float a_maxDistance)
		{
			config.maxSources = 64;
			config.maxDistance = a_maxDistance;
			config.steadySelection = config.remainder = true;
			config.steadyShadows = config.shadowFade = config.noHardCut = config.fadeNoFlash = config.joinFade = true;
			config.playerCarrier = true;
			config.owners = &owners;
		}
		/// The strength the trace gets for the torch this frame.
		float Step(bool a_inScene)
		{
			owners.clear();
			if (a_inScene)
				owners.emplace_back(kPerson, 7u);
			static P::GpuSource sources[P::kMaxSources];
			std::memset(sources, 0, sizeof(sources));
			const float vp[16] = { 1e-4f, 0, 0, 0, 0, 1e-4f, 0, 0, 0, 0, 1e-4f, 0.5f, 0, 0, 0, 1 };
			const float area[4] = { static_cast<float>(camera[0]) - rect, static_cast<float>(camera[1]) - rect, static_cast<float>(camera[0]) + rect, static_cast<float>(camera[1]) + rect };
			g_now = clock += 166667;
			P::SelectWith(source, selector, config, camera, vp, area, frame++, sources, run);
			for (const auto& [light, tag] : selector.Tags())
				if (light == kLight && (tag & P::kTagSourceMask) != 0)
					return 1.0f - static_cast<float>(sources[(tag & P::kTagSourceMask) - 1].info[0] >> P::kSourceStrengthShift) / 255.0f;
			return 0.0f;
		}
	};

	/// Is the character in the ray-traced scene (after its first capture)?
	bool InScene([[maybe_unused]] bool a_was, [[maybe_unused]] double a_distance, float a_rect, double a_x, double a_y)
	{
#if defined(CARRIED_54Z)
		return std::abs(a_x) <= a_rect && std::abs(a_y) <= a_rect && a_distance < (a_was ? 3200.0 : 2840.0);
#else
		namespace T = RayTracingSceneTable;
		const float area[4] = { -a_rect, -a_rect, a_rect, a_rect };
		if (!T::InArea(area, static_cast<float>(a_x), static_cast<float>(a_y)))
			return false;
		std::vector<T::Place> places(2);
		places[0] = { 150.0f, true, true, true, { 12ull << 20, 80000 } };
		places[1] = { static_cast<float>(a_distance), false, true, a_was, { 12ull << 20, 80000 } };
		std::vector<std::uint32_t> order;
		std::vector<std::uint8_t> in;
		T::Admit(places, { 640ull << 20, 4000000 }, SIZE_MAX, order, in);
		return in[1] != 0;
#endif
	}

	int g_failures = 0;
	void Verdict(bool a_ok, const char* a_what)
	{
		if (!a_ok)
			++g_failures;
		std::printf("  %s  %s\n", a_ok ? "ok  " : "FAIL", a_what);
	}
}

int main()
{
#if defined(CARRIED_54Z)
	std::printf("54z's rule: in within 2840, out beyond 3200\n");
#endif
	float worstJump = 0.0f, worstStep = 0.0f, worstDiff = 0.0f;
	int changes = 0;
	for (const float limit : { 1400.0f, 2450.0f, 3500.0f, 6000.0f })
		for (const double speed : { 80.0, 370.0, 900.0, 2500.0 })
			for (const double side : { 0.0, 700.0 }) {
				Run torch(limit), lamp(limit);
				lamp.source.carried = false;
				bool in = false, known = false;
				float before = 0.0f;
				double d = 12000.0;
				bool away = false;
				double enterAt = 0.0, leaveAt = 0.0;
				float enterStrength = 0.0f, leaveStrength = 0.0f;
				while (!away || d < 12000.0) {
					d += (away ? speed : -speed) / 60.0;
					if (d < 150.0)
						away = true;
					const double x = d, y = side;
					const double distance = std::sqrt(x * x + y * y + 100.0 * 100.0);
					const bool now = InScene(in, distance, torch.rect, x, y);
					torch.source.pos[0] = x;  // the person walks
					torch.source.pos[1] = y;
					lamp.camera[0] = -x;  // the same way seen from the camera: the lamp stands, the camera moves
					lamp.camera[1] = -y;
					torch.source.pos[2] = lamp.source.pos[2] = 100.0;
					const float s = torch.Step(now);
					const float fixed = lamp.Step(now);
					if (known) {
						worstStep = std::max(worstStep, std::abs(s - before));
						worstDiff = std::max(worstDiff, std::abs(s - fixed));
						if (now != in) {
							++changes;
							worstJump = std::max(worstJump, std::max(s, before));
							(now ? enterAt : leaveAt) = distance;
							(now ? enterStrength : leaveStrength) = std::max(s, before);
						}
					}
					in = now;
					before = s;
					known = true;
				}
				if (side == 0.0 && speed == 370.0)
					std::printf("  lights up to %4.0f: in the scene from %5.0f (torch shadow at %3.0f %%), out at %5.0f (%3.0f %%)\n", limit, enterAt, enterStrength * 100.0f, leaveAt,
						leaveStrength * 100.0f);
			}
	std::printf("%d entries and exits; the strongest torch shadow that appeared or vanished at once: %.0f %%; largest change in a frame %.4f; carried against fixed %.4f\n",
		changes, worstJump * 100.0f, worstStep, worstDiff);
	Verdict(changes > 0, "the characters did enter and leave");
	Verdict(worstJump == 0.0f, "whenever the character enters or leaves the scene its torch's traced shadow has strength 0");
	Verdict(worstStep <= 1.0f / 30.0f + 2.0f / 255.0f, "the strength moves by at most one fade step (1/30) a frame");
	Verdict(worstDiff <= 1.01f / 255.0f, "a carried light fades as a fixed one (within one step of the strength byte)");

	// What is left. A carried light passes Light Limit Fix at its full strength (LightRegistryCore PresenceTable: dynamic), so what enters or leaves the
	// scene while its strength is above 0 shows or hides its shadow at once.
	std::printf("torch shadow strength (lights up to 3500) where a far character drops or takes its hair, capes and cut-outs (All Parts Within 3150: it takes them at 3045, drops them at 3255):\n");
	for (const float at : { 3045.0f, 3255.0f, 3500.0f, 4025.0f }) {
		Run torch(3500.0f);
		torch.source.pos[0] = at;
		float s = 0.0f;
		for (int f = 0; f < 120; ++f)
			s = torch.Step(true);
		std::printf("  at %4.0f: %3.0f %%\n", at, s * 100.0f);
	}
	std::printf("a torch lit 1000 units from the camera, its bearer in the scene that many frames later:\n");
	for (const int late : { 0, 1, 3, 6, 60 }) {
		Run torch(3500.0f);
		torch.source.pos[0] = 1000.0;
		float jump = 0.0f, last = 0.0f;
		for (int f = 0; f < 90; ++f) {
			torch.source.presence = f == 0 ? 0.0f : 1.0f;
			const float s = torch.Step(f >= late);
			const float shadow = f >= late ? s : 0.0f;  // on a spot the body hides
			if (f > 0)
				jump = std::max(jump, std::abs(shadow - last));
			last = shadow;
		}
		std::printf("  %2d frames: %3.0f %% of the shadow at once\n", late, jump * 100.0f);
	}
	std::printf(g_failures ? "FAILED\n" : "all passed\n");
	return g_failures ? 1 : 0;
}
