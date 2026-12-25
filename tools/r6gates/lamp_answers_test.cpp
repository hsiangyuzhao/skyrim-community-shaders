// Who answers for a light's shadow (RayTracingR6::Producer) on recorded light inputs (a capture's lightrec\frames.bin: the cones, shadow maps and flicker the
// game had). build_lamp_answers.sh builds it with tools\screplay's stand-in engine headers. lamp_answers_test.exe <capture folder...>
//   1 every light with a readable shape is answered by the trace or by name (a user switch, an unreadable cone, no room, nothing to trace)
//   2 a spot's answer goes through the game's mask channel (word 2, a mask entry with its cone), never as the bare ratio: that would light the room
//     outside its cone
//   3 the same outdoors: a spot is no exception there
//   4 a light past Max Distance has no entry of its own but stays in the shared estimate
//   5 its way there, and every other move between the table and the group, is a hand-over: from the first frame to the last its whole light is in the
//     estimate (slot share + group share = 1)
//   9 walking away and back in eight directions, no light that gives light goes between a shadow of the trace's and none from one frame to the next
//  11 a spot in the group alone, a light leaving, more lights than there is room for
//  10 whether the game drew a shadow map for a light changes neither its gliding, nor whether it counts as a window fill
//  12 the number a group light has in the fog and on the water (FroxelLightId): kept, not re-used early, its own
//   8 the first lights of a cleared table are in it whole; one that comes later, also after a jump of the camera, fades in over half a second
//   6 whether the game drew a shadow map for a light changes nothing in how the trace answers it
#include "Features/RayTracing/LightRec.h"
#include "Features/RayTracing/PointLights.h"
#include "Features/RayTracing/R6Producer.h"
#include "Features/RayTracing/SelectorInput.h"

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

	/// Whether the plugin sends the trace out with this frame's lists.
	bool Ran(const RayTracingR6::Producer& a_p)
	{
#if defined(LAMP_OLD) || defined(LAMP_OLD_TRACE)  // LAMP_OLD_TRACE: 55c step 2 before its rework, which asked the table alone
		return a_p.Counts().table > 0;
#else
		return a_p.Counts().table > 0 || a_p.GroupCount() > 0;
#endif
	}

	/// The census as recorded, one light as another kind.
	const P::FrameIn* g_classified = nullptr;
	const RE::BSLight* g_as = nullptr;
	Util::LightCensus::Category g_asCategory{};
	bool ClassifyAs(RE::BSLight* a_light, float a_radius, std::uint32_t, std::uint32_t&, Util::LightCensus::Category& o_category, Util::LightCensus::Traits* o_traits)
	{
		for (const auto& l : g_classified->lights)
			if (l.light == a_light) {
				o_category = a_light == g_as ? g_asCategory : (l.censusHit ? Util::LightCensus::CachedCategory(l.censusEntry, a_radius) : Util::LightCensus::Category::Unknown);
				if (o_traits)
					*o_traits = l.censusHit ? l.censusEntry.traits : Util::LightCensus::Traits{};
				if (o_traits && a_light == g_as && g_asCategory == Util::LightCensus::Category::Fill) {  // one that shines straight down from a window
					o_traits->fillDirectName = true;
					o_traits->fillPluginOnly = false;
				}
			}
		return true;
	}

	struct Run
	{
		RayTracingR6::Producer producer;
		P::Selector selector;
		P::GpuSource sources[P::kMaxSources]{};
		P::SelectorAsks asks;
		const RE::BSLight* as = nullptr;
		Util::LightCensus::Category asCategory{};
		void Frame(const RayTracingLightRec::Frame& a_fr, const P::Config& a_config, const P::FrameIn& a_in, std::uint32_t a_frame)
		{
			P::FrameIn in = a_in;
			g_classified = &a_in;
			g_as = as;
			g_asCategory = asCategory;
			in.classify = as ? &ClassifyAs : nullptr;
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
			// Max Distance shrinks to nothing after a second: every light, beams too, moves into the group.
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
				for (const auto& l : fr.in.lights) {
					if (!usable(l) || !inside(l) || Word(run.producer, l.light) == 0u)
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
						if (usable(l) && inside(l) && !(l.read.shadow && l.read.spot && !l.read.spotValid)) {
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
			// Walking: 40 units a frame (a gallop), 12000 units out and back; a light must not go between answered and unanswered while it is listed. The trace
			// runs while the table or the group has a light (Ran: Backend.cpp pointFrame, RayTracing.cpp PreparePointLights).
			std::size_t switches = 0, steps = 0, empty = 0, moved = 0, early = 0, grouped = 0, strangers = 0;
			for (int way = 0; way < 8; ++way) {
				Run run;
				auto walk = fr;
				std::map<const void*, bool> before;
				std::map<const void*, std::uint32_t> numberOf;                            // a group light's number last frame
				std::map<std::uint32_t, std::pair<const void*, int>> lastUse;  // a number's light, and the last frame it had it
				for (int f = 0; f < 600; ++f) {
					const double d = 40.0 * (f < 300 ? f : 600 - f);
					walk.camera[0] = fr.camera[0] + d * std::cos(way * 0.7853981633974483);
					walk.camera[1] = fr.camera[1] + d * std::sin(way * 0.7853981633974483);
					run.Frame(walk, config, fr.in, 1000 + f);
					const bool ran = Ran(run.producer);
					empty += run.producer.Counts().table == 0 && ran;
					for (const auto& l : fr.in.lights) {
						if (!usable(l) || !inside(l))
							continue;
						const bool answered = ran && Word(run.producer, l.light) != 0u;
						if (const auto it = before.find(l.light); it != before.end() && f > 1) {
							++steps;
							switches += it->second != answered;
						}
						before[l.light] = answered;
#if !defined(LAMP_OLD) && !defined(LAMP_OLD_TRACE)
						const auto answer = run.producer.AnswerOf(l.light);
						if (answer.by != RayTracingR6::LampAnswer::Group) {
							numberOf.erase(l.light);
							continue;
						}
						++grouped;
						const auto number = RayTracingR6::FroxelLightId(answer);
						if (const auto it = numberOf.find(l.light); it != numberOf.end())
							moved += it->second != number;
						numberOf[l.light] = number;
						const auto& g = run.producer.Group()[answer.record];
						const float mine[3] = { static_cast<float>(l.read.pos[0] - walk.camera[0]), static_cast<float>(l.read.pos[1] - walk.camera[1]), static_cast<float>(l.read.pos[2] - walk.camera[2]) };
						strangers += answer.record >= run.producer.GroupCount() || std::abs(g.posRadius[0] - mine[0]) + std::abs(g.posRadius[1] - mine[1]) + std::abs(g.posRadius[2] - mine[2]) > 64.0f;
						auto& use = lastUse[number];
						if (use.first && use.first != l.light && RayTracingR6::FroxelLightId(run.producer.AnswerOf(use.first)) != number && f - use.second < static_cast<int>(RayTracingR6::kGroupRecordRestFrames) && f != use.second)
							++early;
						use = { l.light, f };
#endif
					}
				}
			}
			Check(switches == 0, "walking away and back, no light goes between a traced shadow and none", switches, steps);
			std::printf("    %zu of 4800 frames with an empty table and lights in the group\n", empty);
#if !defined(LAMP_OLD) && !defined(LAMP_OLD_TRACE)
			Check(moved == 0, "a light of the group keeps its number while it is there", moved, grouped);
			Check(early == 0, "no other light takes a number the fog may still remember", early, grouped);
			Check(strangers == 0, "the number leads to the light's own record", strangers, grouped);
#endif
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
			// The strongest round light, as a candle, a fill and a window fill, flickering 30 units aside once: once with a shadow map of the game's and once
			// without. Its answer and everything the trace is told must be the same on every frame.
			const P::LightIn* lamp = nullptr;
			for (const auto& l : fr.in.lights)
				if (usable(l) && inside(l) && !(l.read.shadow && l.read.spot) && (!lamp || l.read.radius * l.read.fade > lamp->read.radius * lamp->read.fade))
					lamp = &l;
			std::size_t differ = 0, records = 0, frames = 0;
			for (const auto kind : { Util::LightCensus::Category::Fixture, Util::LightCensus::Category::Fill, Util::LightCensus::Category::WindowFill }) {
				if (!lamp)
					break;
				P::Config c = config;
				c.windowFill = true;
				c.windowFillStrength = 1.0f;
				c.maxDistance = 1.0e6f;
				Run with, without;
				with.as = without.as = lamp->light;
				with.asCategory = without.asCategory = kind;
				for (std::uint32_t f = 0; f < 60; ++f) {
					P::FrameIn on = fr.in, off = fr.in;
					for (auto* in : { &on, &off })
						for (auto& l : in->lights)
							if (l.light == lamp->light) {
								l.read.shadow = true;
								l.read.spot = false;
								l.read.shadowIndex = in == &on ? 0u : 255u;
								l.read.pos[0] += f >= 30 ? 30.0f : 0.0f;
								if (kind == Util::LightCensus::Category::Fill) {  // white and strong enough for that class
									std::fill_n(l.read.color, 3, 1.0f);
									l.read.fade = std::max(l.read.fade, 4.0f);
								}
							}
					with.Frame(fr, c, on, 1000 + f);
					g_clock -= 16;
					without.Frame(fr, c, off, 1000 + f);
					++frames;
					differ += with.selector.TagFor(lamp->light) != without.selector.TagFor(lamp->light) || Word(with.producer, lamp->light) != Word(without.producer, lamp->light);
					for (std::uint32_t s = 0; s < P::kMaxSources; ++s) {
						P::GpuSource a = with.sources[s], b = without.sources[s];
						a.info[0] &= ~P::kSourceNative;
						b.info[0] &= ~P::kSourceNative;
						records += std::memcmp(&a, &b, sizeof(a)) != 0;
					}
				}
			}
			Check(differ == 0, "a shadow map of the game's changes no light's answer", differ, frames);
			Check(records == 0, "nor how it is traced: its kind, its gliding, its record", records, frames);
		}
		{
			// Every light in the group (Max Distance 1): a spot there still needs its mask channel, with the ratio alone.
			Run run;
			P::Config c = config;
			c.maxDistance = 1.0f;
			for (std::uint32_t f = 0; f < 60; ++f)
				run.Frame(fr, c, fr.in, 1000 + f);
			std::size_t bare = 0, spotsHere = 0;
			for (const auto& l : fr.in.lights) {
				if (!usable(l) || !inside(l) || !(l.read.shadow && l.read.spot && l.read.spotValid) || l.read.shadowIndex >= 4)
					continue;
				++spotsHere;
				bool found = false;
				for (const auto& m : run.selector.MaskEntries())
					found = found || (m.light == l.light && m.spot && m.source == 0u);
				bare += !found || !(run.selector.TagFor(l.light) & P::kTagRemainder);
			}
			Check(bare == 0, "a spot in the group alone has its mask channel and says so", bare, spotsHere);
			// Its light gone from the lists: what is left of an entry counts by its presence, in the group's weight too.
			P::FrameIn half = fr.in;
			c.maxDistance = 1.0e6f;
			for (std::uint32_t f = 0; f < 60; ++f)
				run.Frame(fr, c, fr.in, 1060 + f);
			std::size_t k = 0;
			std::erase_if(half.lights, [&](const P::LightIn&) { return ++k % 2 == 0; });
			run.Frame(fr, c, half, 1120);
			run.Frame(fr, c, half, 1121);
			std::size_t whole = 0, leaving = 0;
			std::set<std::uint32_t> listed;  // the entries of lights still in the lists (a spot's is in its mask bits)
			for (const auto& l : half.lights) {
				const auto tag = run.selector.TagFor(l.light);
				listed.insert((tag & P::kTagSourceMask) ? (tag & P::kTagSourceMask) : ((tag >> P::kTagMaskSourceShift) & P::kTagSourceMask));
			}
			for (std::uint32_t slot = 0; slot < P::kMaxSources; ++slot) {
				const auto& s = run.sources[slot];
				const auto level = (s.info[0] >> 16) & 0xFFu;
				if (!(s.posRadius[3] > 0.0f) || level == 255u || listed.contains(slot + 1))
					continue;  // whole, or one that is still listed and on its way in
				++leaving;
				whole += ShareOf(s) > 0.999f;
			}
			Check(whole == 0, "a light gone from the lists is no longer whole in the estimate", whole, leaving);
		}
		{
			// More lights than the table and the group hold: what is answered is in one of them, and nothing else is.
			P::FrameIn many = fr.in;
			for (auto& l : many.lights)
				l.read.hasParent = false;  // where it is read, not where its fixture holds it
			const auto real = many.lights;
			std::vector<char> keys(2000);
			for (std::uint32_t n = 0; many.lights.size() < 1500 && !real.empty(); ++n) {
				P::LightIn l = real[n % real.size()];
				if (!usable(l) || !inside(l) || l.read.shadow)
					continue;
				l.light = reinterpret_cast<decltype(l.light)>(&keys[n % keys.size()] + 0);
				l.registrySerial = 1000000u + n;
				l.read.owner = nullptr;
				l.read.hasParent = false;
				l.read.pos[2] += 64.0f * static_cast<float>(1 + n / real.size());
				many.lights.push_back(l);
				if (n > 1900)
					break;
			}
			Run run;
			P::Config c = config;
			c.remainderMergeDistance = 0.0f;  // each at its own place
			run.Frame(fr, c, many, 1000);
			std::size_t liars = 0, asked = 0;
			for (const auto& l : many.lights) {
				if (!usable(l) || !inside(l) || l.read.shadow || Word(run.producer, l.light) == 0u)
					continue;
				++asked;
				bool there = false;
				for (const auto& s : run.sources)
					there = there || Same(s, l.read, fr.camera);
				for (std::uint32_t g = 0; g < run.producer.GroupCount() && !there; ++g)
					there = Same(run.producer.Group()[g], l.read, fr.camera);
				if (!there && !run.producer.Holds(l.light)) {  // a second light in the same place is answered as the first (R6Core.h SameLight)
					RayTracingR6::Candidate me, other;
					me.serial = 1;
					other.serial = 2;
					me.owner = l.read.owner;
					for (int k = 0; k < 3; ++k)
						me.pos[k] = static_cast<float>(l.read.pos[k]);
					for (const auto& o : many.lights) {
						other.owner = o.read.owner;
						for (int k = 0; k < 3; ++k)
							other.pos[k] = static_cast<float>(o.read.pos[k]);
						there = there || (o.light != l.light && RayTracingR6::SameLight(me, other));
					}
					liars += !there;
				}
			}
			std::printf("    %zu lights: %u in the group, %u past it\n", many.lights.size(), run.producer.GroupCount(), run.producer.Counts().capLights);
			Check(liars == 0, "a light that says it is answered is in the table or the group", liars, asked);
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
