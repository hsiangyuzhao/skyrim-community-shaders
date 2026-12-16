// (S3.1a C7, tools\screfrender\s31-definitions.md S31.3) TEMPORARY (one package: delete with LegacyPointLights.cpp): see SelectorMirror.h.

#include "SelectorMirror.h"

#include "LegacyPointLights.h"
#include "SelectorInput.h"  // (54g) the gathered run and the fresh read (the mismatch dump)
#include "Utils/LightRegistry.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>
#include <format>
#include <type_traits>

namespace RayTracingSelectorMirror
{
	namespace
	{
		namespace L = LegacyPointLights;
		namespace P = RayTracingPointLights;

		static_assert(sizeof(L::Config) == sizeof(P::Config) && std::is_trivially_copyable_v<L::Config> && std::is_trivially_copyable_v<P::Config>);
		static_assert(sizeof(L::GpuSource) == sizeof(P::GpuSource) && sizeof(L::Stats) == sizeof(P::Stats) && sizeof(L::MaskEntry) == sizeof(P::MaskEntry));
		static_assert(L::kMaxSources == P::kMaxSources && L::kSourceOpening == P::kSourceOpening);
		static_assert(sizeof(P::Stats) == offsetof(P::Stats, cpuMs) + sizeof(float));

		L::Selector g_legacy;
		L::GpuSource g_sources[L::kMaxSources];
		bool g_stopped = false;
		std::string g_reason = "not run yet";
		std::uint64_t g_frames = 0;
		std::string g_difference;
		std::uint32_t g_adoptedFrame = 0;  // (S3.1b B8.SF2)
		// (54g, GitHub Scientist) The comparison goes on after a difference (the frozen copy's result wins on every frame that differs). The
		// first frame of each of the first kDetailed runs of differing frames is logged field by field (FrameDump); the rest are counted.
		constexpr std::uint32_t kDetailed = 8;
		std::uint64_t g_mismatchFrames = 0;
		std::uint32_t g_mismatchFramesForTrace = 0;
		std::uint32_t g_detailed = 0;
		std::uint32_t g_run = 0, g_longestRun = 0;  // consecutive differing frames (the copies' selection memories may stay apart a while)
		std::uint64_t g_runs = 0;
		// (54g review SF2) The current run: its first frame and first difference; later frames with the same first difference / another.
		std::uint32_t g_runStart = 0, g_runSame = 0, g_runOther = 0;
		std::string g_runFirst;
		bool g_runDetailed = false;
		std::uint32_t g_lastMismatchFrame = 0;
		// (54i) Frames on which the engine changed a listed light between the live copy's read and the end of the check (the values the two copies
		// used to differ by in 54g). Both copies now decide from the live copy's values, so such a frame says nothing about the logic: only counted.
		constexpr std::uint32_t kChangedLogged = 3;
		std::uint64_t g_changedFrames = 0, g_changedLights = 0;
		std::string g_changedFirst;
		std::uint64_t g_feedMisses = 0;  // values the frozen copy asked for that were not gathered (none expected)

		template <class S>
		void StatsBytes(const S& a_stats, unsigned char (&o_bytes)[sizeof(P::Stats)]);
		bool SameMask(const L::MaskEntry& a, const P::MaskEntry& b);

		std::uint32_t FormIdOf(const void* a_ref)
		{
			// The light's reference (LightRead::owner, from GetUserData): its form ID, 0xFFFFFFFF when unreadable.
			__try {
				return a_ref ? static_cast<const RE::TESObjectREFR*>(a_ref)->GetFormID() : 0u;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return 0xFFFFFFFFu;
			}
		}

		std::string Bits(float a_value) { return std::format("{}[{:08X}]", a_value, std::bit_cast<std::uint32_t>(a_value)); }

		template <class S>
		std::string SourceText(const S& a_s)
		{
			const std::uint32_t flags = a_s.info[0];
			static constexpr std::pair<std::uint32_t, const char*> kNames[] = { { P::kSourceISL, "ISL" }, { 2u, "bit1" }, { P::kSourceNative, "native" },
				{ P::kSourceSpot, "spot" }, { P::kSourceBeam, "beam" }, { P::kSourceNoPlayer, "noPlayer" }, { P::kSourceAim, "aim" }, { P::kSourceEmitter, "emitter" },
				{ P::kSourceRoomBox, "roomBox" }, { P::kSourceFill, "fill" }, { P::kSourceWindowFill, "windowFill" }, { P::kSourceOpening, "opening(masked)" } };
			std::string names;
			for (const auto& [bit, name] : kNames)
				if (flags & bit)
					names += std::format("{}{}", names.empty() ? "" : "|", name);
			return std::format("pos ({}, {}, {}) radius {}; invRadius {} fadeZone {} sizeBias {} intensity {}; spot ({}, {}, {}) tan {}; flags {:08X} [{}] keep {} "
			                   "strength {}; clearance {} falloff {} owner key {:08X}",
				Bits(a_s.posRadius[0]), Bits(a_s.posRadius[1]), Bits(a_s.posRadius[2]), Bits(a_s.posRadius[3]), Bits(a_s.atten[0]), Bits(a_s.atten[1]),
				Bits(a_s.atten[2]), Bits(a_s.atten[3]), Bits(a_s.spot[0]), Bits(a_s.spot[1]), Bits(a_s.spot[2]), Bits(a_s.spot[3]), flags, names,
				(flags >> P::kSourceKeepShift) & 0xFFu, (flags >> P::kSourceStrengthShift) & 0xFFu, Bits(std::bit_cast<float>(a_s.info[1])),
				Bits(std::bit_cast<float>(a_s.info[2])), a_s.info[3]);
		}

		bool SameRead(const P::LightRead& a, const P::LightRead& b, const char** o_field)
		{
			const auto same = [&](const void* x, const void* y, std::size_t n, const char* a_name) {
				if (std::memcmp(x, y, n) == 0)
					return true;
				*o_field = a_name;
				return false;
			};
			return same(&a.niLight, &b.niLight, sizeof(a.niLight), "niLight") && same(&a.owner, &b.owner, sizeof(a.owner), "owner") &&
			       same(a.pos, b.pos, sizeof(a.pos), "pos") && same(a.color, b.color, sizeof(a.color), "color") && same(&a.fade, &b.fade, sizeof(float), "fade") &&
			       same(&a.radius, &b.radius, sizeof(float), "radius") && same(&a.invRadius, &b.invRadius, sizeof(float), "invRadius") &&
			       same(&a.fadeZone, &b.fadeZone, sizeof(float), "fadeZone") && same(&a.sizeBias, &b.sizeBias, sizeof(float), "sizeBias") &&
			       same(&a.lodDimmer, &b.lodDimmer, sizeof(float), "lodDimmer") && same(&a.flags, &b.flags, sizeof(a.flags), "flags") &&
			       same(&a.shadowIndex, &b.shadowIndex, sizeof(a.shadowIndex), "shadowIndex") && same(&a.shadow, &b.shadow, 1, "shadow") &&
			       same(&a.directional, &b.directional, 1, "directional") && same(&a.used, &b.used, 1, "used") && same(&a.spot, &b.spot, 1, "spot") &&
			       same(&a.spotValid, &b.spotValid, 1, "spotValid") && same(&a.spotFromCamera, &b.spotFromCamera, 1, "spotFromCamera") &&
			       same(a.dir, b.dir, sizeof(a.dir), "dir") && same(a.right, b.right, sizeof(a.right), "right") && same(a.up, b.up, sizeof(a.up), "up") &&
			       same(&a.semiWidth, &b.semiWidth, sizeof(float), "semiWidth") && same(&a.semiHeight, &b.semiHeight, sizeof(float), "semiHeight") &&
			       same(&a.falloff, &b.falloff, sizeof(float), "falloff") && same(a.local, b.local, sizeof(a.local), "local") &&
			       same(a.parentPos, b.parentPos, sizeof(a.parentPos), "parentPos") && same(&a.hasParent, &b.hasParent, 1, "hasParent") &&
			       same(&a.portalStrict, &b.portalStrict, 1, "portalStrict") && same(&a.portalGraph, &b.portalGraph, 1, "portalGraph");
		}

		std::string CensusText(bool a_hit, const Util::LightCensus::ClassEntry& a_e, float a_radius)
		{
			if (!a_hit)
				return "not cached";
			return std::format("{} (label '{}', last asked {}, NiLight {:016X}, owner {:016X})", Util::LightCensus::CategoryName(Util::LightCensus::CachedCategory(a_e, a_radius)),
				a_e.traits.label, a_e.lastFrame, reinterpret_cast<std::uintptr_t>(a_e.niLight), reinterpret_cast<std::uintptr_t>(a_e.owner));
		}

		/// (54i) Which gathered light values the engine has changed by now: counted, and the first frames logged. Nothing is adopted for it.
		void CountEngineChanges(const P::FrameIn& a_in, std::uint32_t a_frame)
		{
			std::uint32_t changed = 0;
			std::string first;
			for (const auto& in : a_in.lights) {
				P::LightRead fresh;
				const bool ok = P::FreshReadLight(in.light, &fresh);
				const char* field = "readable";
				if (ok == in.readOk && (!ok || SameRead(in.read, fresh, &field)))
					continue;
				if (++changed == 1)
					first = std::format("light {:016X}: {} (fade {} -> {}, radius {} -> {})", reinterpret_cast<std::uintptr_t>(in.light), field, in.read.fade,
						fresh.fade, in.read.radius, fresh.radius);
			}
			if (changed == 0)
				return;
			g_changedLights += changed;
			if (g_changedFrames == 0)
				g_changedFirst = std::format("frame {}, {}", a_frame, first);
			if (++g_changedFrames <= kChangedLogged)
				logger::info("[RayTracing] Mirror Check, kind selector: frame {}: the game changed {} light(s) during the check (first: {}); both copies used the "
				             "values read first, so this is not a difference of the selection{}",
					a_frame, changed, first, g_changedFrames == kChangedLogged ? "; further ones are only counted (Visibility Status)" : "");
		}

		/// One light of a differing slot: its identity, the inputs both copies selected from (gathered by the live copy; (54i) the frozen copy is
		/// handed them) against a fresh read now, and the asks the live copy made for it.
		std::string LightText(const RE::BSLight* a_light, const P::SelectorRun& a_run)
		{
			auto* light = const_cast<RE::BSLight*>(a_light);
			const P::LightIn* in = nullptr;
			for (const auto& l : a_run.in.lights)
				if (l.light == a_light) {
					in = &l;
					break;
				}
			std::string text = std::format("light {:016X}", reinterpret_cast<std::uintptr_t>(a_light));
			if (!in)
				return text + ": not in the gathered list";
			auto& registry = Util::LightRegistry::Get();
			P::LightRead fresh;
			const bool freshOk = P::FreshReadLight(light, &fresh);
			const char* field = nullptr;
			const std::string readCmp = !in->readOk || !freshOk ? std::format("read ok gathered {} / fresh {}", in->readOk, freshOk) :
			                            SameRead(in->read, fresh, &field) ? std::string("read: gathered = fresh") :
			                                                                std::format("read DIFFERS at {} (gathered pos ({}, {}, {}) fade {} radius {}; fresh pos ({}, {}, {}) fade {} radius {})",
																				field, Bits(in->read.pos[0]), Bits(in->read.pos[1]), Bits(in->read.pos[2]), Bits(in->read.fade),
																				Bits(in->read.radius), Bits(fresh.pos[0]), Bits(fresh.pos[1]), Bits(fresh.pos[2]), Bits(fresh.fade), Bits(fresh.radius));
			Util::LightCensus::ClassEntry entry;
			const bool freshHit = Util::LightCensus::PeekCached(light, &entry);
			const float radius = in->read.radius;
			const std::uint32_t serial = registry.SerialOf(a_light);
			const float presence = registry.PeekPresenceShare(a_light);
			std::string asks;
			for (const auto& a : a_run.asks.classify)
				if (a.light == a_light) {
					asks += std::format("; census asked (radius {})", Bits(a.radius));
					break;
				}
			for (const auto& a : a_run.asks.history)
				if (a.light == a_light)
					asks += std::format("; history asked: History NiLight {:016X} serial {}, NiLight {:016X} -> legacy answer reset {}, registry answer reset {}",
						reinterpret_cast<std::uintptr_t>(a.historyNiLight), a.historySerial, reinterpret_cast<std::uintptr_t>(a.niLight), a.historyNiLight != a.niLight,
						a.historySerial != serial);
			if (std::find(a_run.asks.presence.begin(), a_run.asks.presence.end(), a_light) != a_run.asks.presence.end())
				asks += "; presence asked";
			return std::format("{} (ref {:08X}, NiLight {:016X}): {}; census gathered {} / fresh {}; registry serial gathered {} / fresh {}; presence gathered {} / "
			                   "fresh {}{}",
				text, FormIdOf(in->read.owner), reinterpret_cast<std::uintptr_t>(in->read.niLight), readCmp, CensusText(in->censusHit, in->censusEntry, radius),
				CensusText(freshHit, entry, radius), in->registrySerial, serial, Bits(in->presence), Bits(presence), asks);
		}

		/// Every difference of the frame (Compare stops at the first), each differing source slot decoded field by field in both copies, and
		/// the lights either copy tagged with that slot.
		std::string FrameDump(const P::GpuSource* a_live, std::uint32_t a_liveScan, const P::Selector& a_sel, std::uint32_t a_legacyScan)
		{
			const P::SelectorRun& run = P::LastEngineRun();
			std::string out = std::format("scan live {} / frozen {}; gathered {} lights (list ok {}, mirror {}, classify budget {})", a_liveScan, a_legacyScan,
				run.in.lights.size(), run.in.listOk, run.in.mirror, run.in.classifyBudget);
			std::uint32_t slots = 0;
			for (std::uint32_t s = 0; s < P::kMaxSources; ++s) {
				P::GpuSource a = a_live[s];
				L::GpuSource b = g_sources[s];
				a.info[0] &= ~P::kSourceOpening;
				b.info[0] &= ~L::kSourceOpening;
				if (std::memcmp(&a, &b, sizeof(a)) == 0)
					continue;
				if (++slots > 6) {
					out += std::format("\n  source {}: differs (not decoded: more than 6 slots)", s);
					continue;
				}
				out += std::format("\n  source {}:\n    live   {}\n    frozen {}", s, SourceText(a_live[s]), SourceText(g_sources[s]));
				std::vector<const RE::BSLight*> lights;
				const auto inSlot = [s](std::uint32_t a_tag) {
					return (a_tag & P::kTagSourceMask) == s + 1 || ((a_tag >> P::kTagSecondShift) & P::kTagSourceMask) == s + 1;
				};
				for (const auto& [l, tag] : a_sel.Tags())
					if (inSlot(tag) && std::find(lights.begin(), lights.end(), l) == lights.end())
						lights.push_back(l);
				for (const auto& [l, tag] : g_legacy.Tags())
					if (inSlot(tag) && std::find(lights.begin(), lights.end(), l) == lights.end())
						lights.push_back(l);
				if (lights.empty())
					out += "\n    no light tagged with this slot in either copy";
				for (const auto* l : lights) {
					std::uint32_t tl = 0, tf = 0;
					for (const auto& [k, tag] : a_sel.Tags())
						if (k == l)
							tl = tag;
					for (const auto& [k, tag] : g_legacy.Tags())
						if (k == l)
							tf = tag;
					out += std::format("\n    tag live {:08X} / frozen {:08X}; {}", tl, tf, LightText(l, run));
				}
			}
			const auto section = [&](bool a_differs, const char* a_name) {
				if (a_differs)
					out += std::format("\n  {} differ", a_name);
			};
			section(a_sel.Tags() != g_legacy.Tags(), "tags");
			{
				const auto& ml = a_sel.MaskEntries();
				const auto& mf = g_legacy.MaskEntries();
				bool differ = ml.size() != mf.size();
				for (std::size_t i = 0; !differ && i < ml.size(); ++i)
					differ = !SameMask(mf[i], ml[i]);
				section(differ, "mask entries");
			}
			section(a_sel.SlotMotion() != g_legacy.SlotMotion(), "slot motion");
			section(a_sel.SlotBeams() != g_legacy.SlotBeams(), "slot beams");
			section(a_sel.FillEmitterBytes() != g_legacy.FillEmitterBytes(), "fill emitter bytes");
			section(a_sel.EmitterSlots() != g_legacy.EmitterSlots(), "emitter slots");
			if (a_sel.Decisions() != g_legacy.Decisions()) {
				out += "\n  decisions differ:";
				std::uint32_t shown = 0;
				for (const auto& [l, d] : a_sel.Decisions()) {
					std::uint16_t f = 0;
					bool found = false;
					for (const auto& [k, e] : g_legacy.Decisions())
						if (k == l) {
							f = e;
							found = true;
						}
					if ((!found || f != d) && shown++ < 4)
						out += std::format("\n    live {:04X} / frozen {}; {}", d, found ? std::format("{:04X}", f) : std::string("none"), LightText(l, run));
				}
			}
			{
				unsigned char sl[sizeof(P::Stats)], sf[sizeof(P::Stats)];
				StatsBytes(a_sel.GetStats(), sl);
				StatsBytes(g_legacy.GetStats(), sf);
				section(std::memcmp(sl, sf, sizeof(sl)) != 0, "stats");
			}
			return out;
		}

		/// Stats as bytes without cpuMs and the padding after its two bools.
		template <class S>
		void StatsBytes(const S& a_stats, unsigned char (&o_bytes)[sizeof(P::Stats)])
		{
			S s;
			std::memcpy(&s, &a_stats, sizeof(S));
			s.cpuMs = 0.0f;
			std::memcpy(o_bytes, &s, sizeof(S));
			const auto clearAfter = [&](std::size_t a_bool, std::size_t a_next) { std::memset(o_bytes + a_bool + 1, 0, a_next - a_bool - 1); };
			clearAfter(offsetof(S, fixedMerge), offsetof(S, fixedMergeDistance));
			clearAfter(offsetof(S, cameraInRoom), offsetof(S, fading));
		}

		bool SameMask(const L::MaskEntry& a, const P::MaskEntry& b)
		{
			return a.light == b.light && a.channel == b.channel && a.source == b.source && a.spot == b.spot && !std::memcmp(a.pos, b.pos, sizeof(a.pos)) &&
			       !std::memcmp(a.world, b.world, sizeof(a.world)) && !std::memcmp(a.dir, b.dir, sizeof(a.dir)) && !std::memcmp(a.right, b.right, sizeof(a.right)) &&
			       !std::memcmp(a.up, b.up, sizeof(a.up)) && !std::memcmp(&a.semiWidth, &b.semiWidth, sizeof(float)) &&
			       !std::memcmp(&a.semiHeight, &b.semiHeight, sizeof(float)) && !std::memcmp(&a.falloff, &b.falloff, sizeof(float));
		}

		/// The first output that differs (empty: none).
		std::string Compare(const P::GpuSource* a_live, std::uint32_t a_liveScan, const P::Selector& a_sel, std::uint32_t a_legacyScan)
		{
			if (a_liveScan != a_legacyScan)
				return std::format("scan: live {}, frozen {}", a_liveScan, a_legacyScan);
			for (std::uint32_t s = 0; s < P::kMaxSources; ++s) {
				P::GpuSource a = a_live[s];
				L::GpuSource b = g_sources[s];
				a.info[0] &= ~P::kSourceOpening;
				b.info[0] &= ~L::kSourceOpening;
				if (std::memcmp(&a, &b, sizeof(a)) != 0)
					return std::format("GpuSource {}", s);
			}
			if (a_sel.Tags() != g_legacy.Tags())
				return std::format("tags: live {}, frozen {}", a_sel.Tags().size(), g_legacy.Tags().size());
			const auto& ml = a_sel.MaskEntries();
			const auto& mf = g_legacy.MaskEntries();
			if (ml.size() != mf.size())
				return std::format("mask entries: live {}, frozen {}", ml.size(), mf.size());
			for (std::size_t i = 0; i < ml.size(); ++i)
				if (!SameMask(mf[i], ml[i]))
					return std::format("mask entry {}", i);
			if (a_sel.SlotMotion() != g_legacy.SlotMotion())
				return "slot motion";
			if (a_sel.SlotBeams() != g_legacy.SlotBeams())
				return "slot beams";
			if (a_sel.FillEmitterBytes() != g_legacy.FillEmitterBytes())
				return "fill emitter bytes";
			if (a_sel.EmitterSlots() != g_legacy.EmitterSlots())
				return "emitter slots";
			if (a_sel.Decisions() != g_legacy.Decisions())
				return std::format("decisions: live {}, frozen {}", a_sel.Decisions().size(), g_legacy.Decisions().size());
			unsigned char sl[sizeof(P::Stats)], sf[sizeof(P::Stats)];
			StatsBytes(a_sel.GetStats(), sl);
			StatsBytes(g_legacy.GetStats(), sf);
			if (std::memcmp(sl, sf, sizeof(sl)) != 0) {
				std::size_t at = 0;
				while (at < sizeof(sl) && sl[at] == sf[at])
					++at;
				return std::format("stats (byte {})", at);
			}
			return {};
		}

		void Stop(std::string a_reason)
		{
			if (g_stopped)
				return;
			g_stopped = true;
			g_reason = std::move(a_reason);
			logger::info("[RayTracing] Mirror Check, kind selector: not running: {}", g_reason);
		}
	}

	std::uint32_t Run(const P::Config& a_config, const double a_camera[3], const float a_viewProj[16], const float a_rect[4], std::uint32_t a_frame,
		P::GpuSource* io_sources, P::Selector& io_live, std::uint32_t a_liveScan)
	{
		auto& registry = Util::LightRegistry::Get();
		if (g_stopped)
			return a_liveScan;
		if (!registry.MirrorActive()) {
			Stop("the Light Registry Mirror Check is off (the frozen copy missed a frame: it cannot resume this session)");
			return a_liveScan;
		}
		if (registry.ConsumerClassifyBudget(a_config.classifyBudget) > 0) {
			Stop("the old mode classifies inside Select (Classify Lights During Loading is off; it cannot resume this session)");
			return a_liveScan;
		}
		Util::LightRegistry::Registry::MirrorTimer timer(true);
		L::Config config;
		std::memcpy(&config, &a_config, sizeof(config));
		// (S3.1a-fix B1) Both copies take the live Select's start tick: one time step (fades, glide, hold windows) for both.
		g_legacy.UseStartQpc(io_live.LastSelectQpc());
		// (54i) And the same inputs: the values the live copy gathered this frame (it ran right before this, on this thread).
		const P::FrameIn& gathered = P::LastEngineRun().in;
		g_legacy.UseGathered(&gathered);
		const std::uint32_t legacyScan = g_legacy.Select(config, a_camera, a_viewProj, a_rect, a_frame, g_sources);
		if (const std::uint32_t misses = g_legacy.GatheredMisses(); misses > 0) {
			if (g_feedMisses == 0)
				logger::warn("[RayTracing] Mirror Check, kind selector: frame {}: {} value(s) the frozen copy asked for were not among the gathered inputs (read "
				             "from the game instead; a difference on such a frame may come from that)",
					a_frame, misses);
			g_feedMisses += misses;
		}
		CountEngineChanges(gathered, a_frame);
		if (g_legacy.LastSelectQpc() != io_live.LastSelectQpc()) {
			// A clock-feed slip, not a selection difference: reported as such, nothing swapped, not counted as a mismatch.
			Stop(std::format("the frozen copy did not take the live start tick (live {}, frozen {}): a clock-feed error, not a selection difference",
				io_live.LastSelectQpc(), g_legacy.LastSelectQpc()));
			return a_liveScan;
		}
		++g_frames;
		std::string difference = Compare(io_sources, a_liveScan, io_live, legacyScan);
		if (difference.empty()) {
			g_reason.clear();
			if (g_run > 0 && g_runDetailed)
				logger::info("[RayTracing] Mirror Check, kind selector: identical again at frame {} after a run of {} differing frame(s) (from frame {}); after its "
				             "first frame: {} with the same first difference ({}), {} with another (may be after-effects of adopting the frozen result)",
					a_frame, g_run, g_runStart, g_runSame, g_runFirst, g_runOther);
			g_run = 0;
			return a_liveScan;
		}
		if (g_mismatchFrames == 0)
			g_difference = std::format("frame {}: {}", a_frame, difference);  // the first one (Status)
		++g_mismatchFrames;
		++g_mismatchFramesForTrace;
		g_lastMismatchFrame = a_frame;
		const bool runStart = g_run++ == 0;
		if (runStart) {
			++g_runs;
			g_runStart = a_frame;
			g_runFirst = difference;
			g_runSame = g_runOther = 0;
			g_runDetailed = false;
		} else
			++(difference == g_runFirst ? g_runSame : g_runOther);
		g_longestRun = std::max(g_longestRun, g_run);
		registry.Mismatch(Util::LightRegistry::Kind::Selector, [&] { return std::format("frame {}: {}", a_frame, difference); });
		// (54g) The first frame of each of the first kDetailed runs field by field (both records decoded, the lights in the slot with their identity,
		// the gathered inputs against a fresh read, the asks the live copy made). (54g review SF2) Per run, not per frame: one divergence is usually a
		// run of frames, and its later frames may only show the after-effects of adopting the frozen result; they are counted, and the run's end
		// logs whether they kept the first frame's difference. Before the frozen result is adopted below (the dump reads both copies).
		if (runStart) {
			if (g_detailed < kDetailed) {
				++g_detailed;
				g_runDetailed = true;
				logger::warn("[RayTracing] Mirror Check, kind selector: frame {} differs, a new run ({} of {} runs logged in detail; first difference: {}):\n  {}",
					a_frame, g_detailed, kDetailed, difference, FrameDump(io_sources, a_liveScan, io_live, legacyScan));
			} else if (g_detailed == kDetailed) {
				++g_detailed;
				logger::warn("[RayTracing] Mirror Check, kind selector: more runs of differing frames are only counted (Visibility Status, F7 sel_mirror_mismatch)");
			}
		}
		// Legacy wins (S21.4) for this frame, completely (S3.1a-fix SF1): the sources and scan here, every other output a consumer reads below.
		// (54g) The comparison goes on (Scientist): each differing frame uses the frozen copy's result. The live selection memory is not reset to
		// the frozen one, so a difference in memory shows as a run of differing frames (counted, the longest run in the status).
		std::memcpy(io_sources, g_sources, sizeof(g_sources));
		io_live.AdoptOutputs(g_legacy);
		g_adoptedFrame = a_frame;
		return legacyScan;
	}

	std::uint32_t TakeTraceMismatchFrames()
	{
		const std::uint32_t n = g_mismatchFramesForTrace;
		g_mismatchFramesForTrace = 0;
		return n;
	}

	std::uint32_t AdoptedFrame() { return g_adoptedFrame; }

	void Clear() { g_legacy.Clear(); }

	void ForgetHistory() { g_legacy.ForgetHistory(); }

	std::string Status()
	{
		const std::string differing = g_mismatchFrames == 0 ? std::string("all identical") :
		                                                      std::format("{} differing (the old result used on each; {} run(s), longest {} frames, last at frame {}; first {})",
																  g_mismatchFrames, g_runs, g_longestRun, g_lastMismatchFrame, g_difference);
		// (54i) Separate from the differences: the game changing a light while the check ran.
		std::string changed = g_changedFrames == 0 ? std::string("; no light changed by the game during the check") :
		                                             std::format("; the game changed a light during the check on {} frame(s) ({} lights; not a difference, nothing replaced; first {})",
														 g_changedFrames, g_changedLights, g_changedFirst);
		if (g_feedMisses > 0)
			changed += std::format("; {} value(s) not among the gathered inputs", g_feedMisses);
		if (g_stopped)
			return std::format("Selector (frozen copy): not running: {}; {} frames compared, {}{}", g_reason, g_frames, differing, changed);
		if (g_frames == 0)
			return "Selector (frozen copy): not run yet (Ray Tracing has not selected point lights this session)";
		return std::format("Selector (frozen copy): running, {} frames compared, {}{}", g_frames, differing, changed);
	}
}
