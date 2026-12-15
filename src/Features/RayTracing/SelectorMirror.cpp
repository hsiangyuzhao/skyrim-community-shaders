// (S3.1a C7, tools\screfrender\s31-definitions.md S31.3) TEMPORARY (one package: delete with LegacyPointLights.cpp): see SelectorMirror.h.

#include "SelectorMirror.h"

#include "LegacyPointLights.h"
#include "Utils/LightRegistry.h"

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
		const std::uint32_t legacyScan = g_legacy.Select(config, a_camera, a_viewProj, a_rect, a_frame, g_sources);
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
			return a_liveScan;
		}
		g_difference = std::format("frame {}: {}", a_frame, difference);
		registry.Mismatch(Util::LightRegistry::Kind::Selector, [&] { return g_difference; });
		// Legacy wins (S21.4) for this frame, completely (S3.1a-fix SF1): the sources and scan here, every other output a consumer reads below.
		std::memcpy(io_sources, g_sources, sizeof(g_sources));
		io_live.AdoptOutputs(g_legacy);
		g_adoptedFrame = a_frame;
		Stop(std::format("diverged at {} (the frozen copy's whole result was used that frame)", g_difference));
		return legacyScan;
	}

	std::uint32_t AdoptedFrame() { return g_adoptedFrame; }

	void Clear() { g_legacy.Clear(); }

	void ForgetHistory() { g_legacy.ForgetHistory(); }

	std::string Status()
	{
		if (g_stopped)
			return std::format("Selector (frozen copy): not running: {}; {} frames compared{}", g_reason, g_frames,
				g_difference.empty() ? std::string() : std::format("; first difference {}", g_difference));
		if (g_frames == 0)
			return "Selector (frozen copy): not run yet (Ray Tracing has not selected point lights this session)";
		return std::format("Selector (frozen copy): running, {} frames compared, all identical", g_frames);
	}
}
