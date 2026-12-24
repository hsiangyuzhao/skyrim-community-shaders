// Who answers for a light's shadow (RayTracingR6::Producer) on recorded light inputs (a capture's lightrec\frames.bin: the cones, shadow maps and flicker the
// game had). build_lamp_answers.sh builds it with tools\screplay's stand-in engine headers. lamp_answers_test.exe <capture folder...>
//   1 every light with a readable shape is answered by the trace or by name (a user switch, an unreadable cone, no room, nothing to trace)
//   2 a spot's answer goes through the game's mask channel (word 2, a mask entry with its cone), never as the bare ratio: that would light the room
//     outside its cone
//   3 the same outdoors: a spot is no exception there
//   4 a light past Max Distance has no entry of its own but stays in the shared estimate
//   5 its way there, and every other move between the table and the group, is a hand-over: from the first frame to the last its whole light is in the
//     estimate (slot share + group share = 1)
//   6 whether the game drew a shadow map for a light changes nothing in how the trace answers it
//   7 merged emitters stay where they are while the lights do: whatever the lists' order, a light gone for a moment, an address given to another light; a
//     table entry whose emitter stands for other lights drops its shadow history
//   8 the first lights of a cleared table are in it whole; one that comes later, also after a jump of the camera, fades in over half a second
#include "Features/RayTracing/LightRec.h"
#include "Features/RayTracing/PointLights.h"
#include "Features/RayTracing/R6Producer.h"
#include "Features/RayTracing/SelectorInput.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>

namespace P = RayTracingPointLights;
namespace
{
	int g_failed = 0;
	void Check(bool a_ok, const char* a_what, std::size_t a_bad = 0, std::size_t a_of = 0)
	{
		std::printf("  %s %s (%zu wrong of %zu)\n", a_ok ? "ok  " : "FAIL", a_what, a_bad, a_of);
		g_failed += a_ok ? 0 : 1;
	}
	std::int64_t g_clock = 0;
	std::int64_t Clock() { return g_clock; }

	/// Light Limit Fix's word for a light (RayTracing::R6ContractWord), also as it was before 55c.
	template <class T>
	std::uint32_t Word(const T& a_p, const void* a_light)
	{
		if constexpr (requires { a_p.AnswerOf(a_light); }) {
			const auto a = a_p.AnswerOf(a_light);
			return !a.Traced() ? 0u : (a.spot ? 2u : 1u);
		} else
			return (a_p.Excludes(a_light) || !a_p.Covers(a_light)) ? 0u : 1u;
	}
	template <class T>
	bool Named(const T& a_p, const void* a_light)
	{
		if constexpr (requires { a_p.AnswerOf(a_light); }) {
			const auto a = a_p.AnswerOf(a_light);
			return a.by != std::remove_cvref_t<decltype(a.by)>::NotTraced;
		}
		else
			return a_p.Excludes(a_light) || a_p.Covers(a_light);
	}

	struct Run
	{
		RayTracingR6::Producer producer;
		P::Selector selector;
		P::GpuSource sources[P::kMaxSources]{};
		P::SelectorAsks asks;
		void Frame(const RayTracingLightRec::Frame& a_fr, const P::Config& a_config, const P::FrameIn& a_in, std::uint32_t a_frame)
		{
			P::FrameIn in = a_in;
			in.classify = nullptr;
			in.logSpot = nullptr;
			in.stableId = nullptr;
			in.qpc = &Clock;
			in.msPerTick = 1.0;
			g_clock += 16;
			producer.SetMergedEmitters(true);
			producer.Select(selector, a_config, a_fr.camera, a_fr.rect, a_frame, sources, in, asks);
			selector.Publish(true);
		}
	};
	P::Config ConfigOf(const RayTracingLightRec::Frame& a_fr)
	{
		P::Config c;
		std::memcpy(&c, a_fr.config.data(), sizeof(c));
		c.forced = nullptr;
		c.owners = a_fr.hasOwners ? &a_fr.owners : nullptr;
		c.reachPoint = nullptr;
		c.labelSlots = false;
		return c;
	}
	/// The share of a light the slot ray and the ratio can show together: what the kernel makes of its records (TracePointLightsCS GroupShare).
	float ShareOf(const P::GpuSource& a_s)
	{
#ifdef LAMP_OLD
		return static_cast<float>((a_s.info[0] >> 16) & 0xFF) / 255.0f;
#else
		return (a_s.info[0] & P::kSourceLeaving) ? static_cast<float>((a_s.info[0] >> 16) & 0xFF) / 255.0f : 1.0f;
#endif
	}
	bool Same(const P::GpuSource& a_s, const P::LightRead& a_r, const double a_camera[3])
	{
		double d = 0;
		for (int k = 0; k < 3; ++k) {
			const double e = a_s.posRadius[k] + a_camera[k] - a_r.pos[k];
			d += e * e;
		}
		return a_s.posRadius[3] > 0.0f && d < 1.0;
	}

	void Capture(const char* a_folder)
	{
		RayTracingLightRec::Recording rec;
		std::string error;
		if (!RayTracingLightRec::Read(a_folder, rec, error)) {
			std::printf("%s: %s\n", a_folder, error.c_str());
			++g_failed;
			return;
		}
		const auto& fr = rec.frames.back();
		P::Config config = ConfigOf(fr);
		std::printf("%s: %zu lights, %s\n", a_folder, fr.in.lights.size(), config.interior ? "indoors" : "outdoors");
		const auto usable = [](const P::LightIn& l) {
			return l.readOk && l.read.niLight && l.read.used && !l.read.directional && l.read.radius > 0.0f && l.read.fade >= 0.0f && l.registrySerial != 0u &&
			       std::min({ l.read.color[0], l.read.color[1], l.read.color[2] }) >= 0.0f && std::max({ l.read.color[0], l.read.color[1], l.read.color[2] }) * l.read.fade > 0.02f;
		};
		const auto inside = [&](const P::LightIn& l) { return l.read.pos[0] >= fr.rect[0] && l.read.pos[1] >= fr.rect[1] && l.read.pos[0] <= fr.rect[2] && l.read.pos[1] <= fr.rect[3]; };
		std::size_t spots = 0, badCone = 0;
		for (const auto& l : fr.in.lights)
			if (usable(l) && l.read.shadow && l.read.spot)
				++(l.read.spotValid ? spots : badCone);
		std::printf("  spots %zu, with an unreadable cone %zu\n", spots, badCone);

		for (const bool interior : { config.interior, !config.interior }) {
			P::Config c = config;
			c.interior = interior;
			Run run;
			for (std::uint32_t f = 0; f < 60; ++f)
				run.Frame(fr, c, fr.in, 1000 + f);
			std::size_t unnamed = 0, all = 0, bareSpots = 0, noMask = 0, spot = 0;
			for (const auto& l : fr.in.lights) {
				if (!usable(l) || !inside(l))
					continue;
				++all;
				unnamed += Named(run.producer, l.light) ? 0 : 1;
				if (!(l.read.shadow && l.read.spot && l.read.spotValid))
					continue;
				++spot;
				bareSpots += Word(run.producer, l.light) != 2u;
				if (l.read.shadowIndex < 4) {
					bool found = false;
					for (const auto& m : run.selector.MaskEntries())
						found = found || (m.light == l.light && m.spot && m.semiWidth == l.read.semiWidth);
					noMask += found ? 0 : 1;
				}
			}
			std::printf(" as if %s:\n", interior ? "indoors" : "outdoors");
#ifndef LAMP_OLD
			if (interior == config.interior)
				std::printf("  table %u, group alone %u, past both %u, past Max Distance %u\n", run.producer.Counts().table, run.producer.Counts().groupOnly, run.producer.Counts().capLights, run.producer.Counts().beyondDistance);
#endif
			Check(unnamed == 0, "every light has an answer or a named reason", unnamed, all);
			Check(bareSpots == 0, "a spot is answered through its mask channel, not by the bare ratio", bareSpots, spot);
			Check(noMask == 0, "and its channel is written with its cone", noMask, spot);
		}
		{
			// Max Distance shrinks to nothing after a second: every light but the beams moves into the group.
			Run run;
			P::Config c = config;
			c.maxDistance = 1.0e6f;
			std::size_t breaks = 0, samples = 0, left = 0, lost = 0, of = 0;
			for (std::uint32_t f = 0; f < 160; ++f) {
				if (f == 60)
					c.maxDistance = 1.0f;
				if (f == 110)
					c.maxDistance = 1.0e6f;
				run.Frame(fr, c, fr.in, 1000 + f);
				if (run.producer.Counts().capLights > 0)
					continue;
				for (const auto& l : fr.in.lights) {
					if (!usable(l) || !inside(l) || l.read.shadow || Word(run.producer, l.light) == 0u)
						continue;
					float share = 0.0f;
					for (const auto& s : run.sources)
						if (Same(s, l.read, fr.camera))
							share = std::max(share, ShareOf(s));
					for (std::uint32_t g = 0; g < run.producer.GroupCount(); ++g)
						if (Same(run.producer.Group()[g], l.read, fr.camera))
							share = std::max(share, ShareOf(run.producer.Group()[g]));
					if (share == 0.0f)
						continue;  // a merged emitter's record: not at its light
					++samples;
					breaks += share < 0.999f ? 1 : 0;
				}
				if (f == 109)
					for (const auto& l : fr.in.lights)
						if (usable(l) && inside(l) && !l.read.shadow) {
							++of;
							left += run.producer.Holds(l.light) ? 1 : 0;
							lost += Word(run.producer, l.light) == 0u ? 1 : 0;
						}
			}
			Check(left == 0, "past Max Distance no light keeps a table entry", left, of);
			Check(lost == 0, "and every one stays in the shared estimate", lost, of);
			Check(breaks == 0, "a light is whole in the estimate on every frame of its way", breaks, samples);
		}
		{
			const auto presence = [](const Run& a_run, std::uint32_t s) { return a_run.sources[s].posRadius[3] > 0.0f ? static_cast<int>((a_run.sources[s].info[0] >> 16) & 0xFF) : -1; };
			const auto partly = [&](const Run& a_run, std::size_t& o_of) {
				std::size_t n = 0;
				o_of = 0;
				for (std::uint32_t s = 0; s < P::kMaxSources; ++s) {
					o_of += presence(a_run, s) >= 0;
					n += presence(a_run, s) >= 0 && presence(a_run, s) < 255;
				}
				return n;
			};
			Run run;
			P::FrameIn nothing = fr.in;
			nothing.lights.clear();
			for (std::uint32_t f = 0; f < 5; ++f)
				run.Frame(fr, config, nothing, 1000 + f);  // the game's lists fill late
			run.Frame(fr, config, fr.in, 1005);
			std::size_t of = 0;
			std::size_t half = partly(run, of);
			Check(half == 0, "the first lights of a new table are in it whole", half, of);
			run.producer.Clear();
			run.Frame(fr, config, fr.in, 1006);
			half = partly(run, of);
			Check(half == 0, "and again after it was cleared (a save loaded, another place)", half, of);
			// One light in five leaves for a second and returns, with the camera somewhere else.
			P::FrameIn fewer = fr.in;
			std::erase_if(fewer.lights, [](const P::LightIn& l) { return l.registrySerial % 5 == 1; });
			for (std::uint32_t f = 0; f < 70; ++f)
				run.Frame(fr, config, fewer, 1007 + f);
			int before[P::kMaxSources];
			for (std::uint32_t s = 0; s < P::kMaxSources; ++s)
				before[s] = presence(run, s);
			auto jumped = fr;
			jumped.camera[0] += 200.0;
			std::size_t entered = 0, abrupt = 0;
			for (std::uint32_t f = 0; f < 40; ++f) {
				run.Frame(jumped, config, fr.in, 1077 + f);
				for (std::uint32_t s = 0; s < P::kMaxSources; ++s) {
					const int now = presence(run, s), was = std::max(before[s], 0);
					entered += before[s] < 0 && now >= 0;
					abrupt += now >= 0 && now > was + 10;  // 16 ms of 500: 8 of 255
					before[s] = now;
				}
			}
			half = partly(run, of);
			Check(abrupt == 0 && half == 0, "a light that comes later fades in, and is whole after half a second", abrupt + half, entered);
		}
		{
			// The lists in another order every frame; one light in seven away for half a second; every address handed round.
			struct Emitter
			{
				std::uint32_t slot;
				float at[4];  // position, radius
			};
			const auto emitters = [&](const Run& a_run, const P::FrameIn& a_in) {
				std::map<std::uint32_t, Emitter> out;  // the lamps in the table, by registry serial (a fill's size is its own, and follows the lights about it)
				for (const auto& l : a_in.lights) {
					const auto tag = a_run.selector.TagFor(l.light);
					const std::uint32_t s = tag & P::kTagSourceMask;
					if (s == 0u || s > P::kMaxSources || (a_run.sources[s - 1].info[0] & (P::kSourceSpot | P::kSourceFill | P::kSourceWindowFill)))
						continue;
					const auto& r = a_run.sources[s - 1];
					out[l.registrySerial] = { s - 1, { r.posRadius[0], r.posRadius[1], r.posRadius[2], r.spot[3] } };
				}
				return out;
			};
			P::FrameIn still = fr.in;
			for (auto& l : still.lights)
				l.read.hasParent = false;
			Run run, again;
			std::size_t moved = 0, checks = 0, unlike = 0, kept = 0;
			std::map<std::uint32_t, Emitter> before;
			for (std::uint32_t f = 0; f < 200; ++f) {
				P::FrameIn in = still;
				std::rotate(in.lights.begin(), in.lights.begin() + (f * 7) % std::max<std::size_t>(in.lights.size(), 1), in.lights.end());
				if (f >= 100 && f < 130)
					std::erase_if(in.lights, [](const P::LightIn& l) { return l.registrySerial % 7 == 3; });
				if (f >= 150 && in.lights.size() > 1) {  // the addresses move on by one light, the lights do not
					auto* first = in.lights.front().light;
					for (std::size_t i = 0; i + 1 < in.lights.size(); ++i)
						in.lights[i].light = in.lights[i + 1].light;
					in.lights.back().light = first;
				}
				run.Frame(fr, config, in, 1000 + f);
				g_clock -= 16;
				again.Frame(fr, config, in, 1000 + f);
				const auto now = emitters(run, in);
				unlike += std::memcmp(run.sources, again.sources, sizeof(run.sources)) != 0;
				if (f > 80)
					for (const auto& [serial, e] : now)
						if (const auto it = before.find(serial); it != before.end()) {
							double d = 0;
							for (int k = 0; k < 4; ++k)
								d += (e.at[k] - it->second.at[k]) * (e.at[k] - it->second.at[k]);
							++checks;
							if (d > 0.01) {
								if (++moved <= 6)
									std::printf("    frame %u, light %u, slot %u: by %.2f, radius %.2f -> %.2f\n", f, serial, e.slot, std::sqrt(d), it->second.at[3], e.at[3]);
								kept += run.selector.SlotMotion()[e.slot] != 255;
							}
						}
				before = now;
			}
			Check(moved == 0, "no emitter moves while no light does", moved, checks);
			Check(kept == 0, "an emitter that moved dropped its shadow history", kept, moved);
			Check(unlike == 0, "the same lights give the same emitters again", unlike, 200);
		}
		{
			// The same lights, once with the game's shadow maps and once without: the same tags for the omnis.
			Run with, without;
			P::FrameIn none = fr.in;
			for (auto& l : none.lights)
				if (l.read.shadow && !l.read.spot)
					l.read.shadowIndex = 255;
			for (std::uint32_t f = 0; f < 60; ++f) {
				with.Frame(fr, config, fr.in, 1000 + f);
				without.Frame(fr, config, none, 1000 + f);
			}
			std::size_t differ = 0, omni = 0, records = 0;
			for (const auto& l : fr.in.lights)
				if (usable(l) && l.read.shadow && !l.read.spot && l.read.shadowIndex < 4) {
					++omni;
					differ += with.selector.TagFor(l.light) != without.selector.TagFor(l.light) || Word(with.producer, l.light) != Word(without.producer, l.light);
				}
			for (std::uint32_t s = 0; s < P::kMaxSources; ++s) {
				P::GpuSource a = with.sources[s], b = without.sources[s];
				a.info[0] &= ~P::kSourceNative;
				b.info[0] &= ~P::kSourceNative;
				records += std::memcmp(&a, &b, sizeof(a)) != 0;
			}
			Check(differ == 0, "a shadow map of the game's changes no light's answer", differ, omni);
			Check(records == 0, "nor how it is traced", records, omni);
		}
	}
}

int main(int a_argc, char** a_argv)
{
	for (int i = 1; i < a_argc; ++i)
		Capture(a_argv[i]);
	std::printf("%s\n", g_failed ? "FAILED" : "all passed");
	return g_failed ? 1 : 0;
}
