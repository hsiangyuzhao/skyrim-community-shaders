#include "Utils/RuntimeCompile.h"

#include "Globals.h"
#include "Menu.h"

#include <array>
#include <atomic>
#include <bit>
#include <deque>
#include <format>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace Util::RuntimeCompile
{
	namespace
	{
		std::atomic<DWORD> g_mainThread{ 0 };
		std::atomic<bool> g_dataLoaded{ false };
		std::atomic<bool (*)()> g_loadingProvider{ nullptr };
		thread_local int t_prewarm = 0;
		thread_local bool t_nextDiagnostic = false;

		constexpr std::size_t kKinds = static_cast<std::size_t>(Kind::kCount);
		constexpr std::size_t kWhens = static_cast<std::size_t>(When::kCount);

		struct Recent
		{
			std::string name;
			Kind kind;
			When when;
			double ms;
		};

		struct State
		{
			std::mutex mutex;
			std::array<std::array<std::uint64_t, kKinds>, kWhens> count{};
			std::array<double, kWhens> ms{};
			std::deque<Recent> recentVisible;  // the last 10 visible-frame compiles
			std::deque<Recent> recentMenu;     // the last 10 with F11 open
			std::unordered_map<std::string, std::uint32_t> logCounts;
			double psoWaitMs = 0.0, psoWaitVisibleMs = 0.0;
			std::uint32_t psoWaits = 0, psoWaitsVisible = 0;
			// Per frame (F7).
			FrameCounts frame;
			std::vector<std::pair<std::string, std::function<std::pair<std::uint32_t, std::uint32_t>()>>> progress;
		};

		State& S()
		{
			static State s;
			return s;
		}

		std::int64_t Qpc()
		{
			LARGE_INTEGER t;
			QueryPerformanceCounter(&t);
			return t.QuadPart;
		}

		double QpcMs(std::int64_t a_ticks)
		{
			static const double toMs = [] {
				LARGE_INTEGER f;
				QueryPerformanceFrequency(&f);
				return f.QuadPart > 0 ? 1000.0 / static_cast<double>(f.QuadPart) : 0.0;
			}();
			return static_cast<double>(a_ticks) * toMs;
		}

		bool BehindLoadingScreen()
		{
			if (auto* ui = globals::game::ui) {
				if (ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME) || ui->IsMenuOpen(RE::MainMenu::MENU_NAME))
					return true;
			}
			if (auto provider = g_loadingProvider.load(std::memory_order_relaxed))
				return provider();
			return false;
		}

		/// The first 20 of a name, then every doubling (as the ray tracer's MissToLog). 0 = do not log.
		std::uint32_t ToLog(State& a_s, const std::string& a_key)
		{
			const std::uint32_t n = ++a_s.logCounts[a_key];
			return n <= 20u || std::has_single_bit(n) ? n : 0u;
		}

		void Record(Kind a_kind, std::string_view a_name, double a_ms, When a_when)
		{
			auto& s = S();
			std::uint32_t logN = 0;
			{
				std::scoped_lock lock(s.mutex);
				++s.count[static_cast<std::size_t>(a_when)][static_cast<std::size_t>(a_kind)];
				s.ms[static_cast<std::size_t>(a_when)] += a_ms;
				switch (a_when) {
				case When::kVisible:
					++s.frame.visN;
					s.frame.visMs += static_cast<float>(a_ms);
					s.recentVisible.push_back({ std::string(a_name), a_kind, a_when, a_ms });
					if (s.recentVisible.size() > 10)
						s.recentVisible.pop_front();
					logN = ToLog(s, std::format("v|{}|{}", KindName(a_kind), a_name));
					break;
				case When::kMenu:
					++s.frame.menuN;
					s.frame.menuMs += static_cast<float>(a_ms);
					s.recentMenu.push_back({ std::string(a_name), a_kind, a_when, a_ms });
					if (s.recentMenu.size() > 10)
						s.recentMenu.pop_front();
					logN = ToLog(s, std::format("m|{}|{}", KindName(a_kind), a_name));
					break;
				case When::kDiagnostic:
					++s.frame.diagN;
					logN = ToLog(s, std::format("d|{}|{}", KindName(a_kind), a_name));
					break;
				case When::kBackground:
					++s.frame.bgN;
					break;
				default:
					break;
				}
			}
			if (logN == 0)
				return;
			if (a_when == When::kVisible)
				logger::warn("[RuntimeCompile] {} \"{}\" on a visible gameplay frame: {:.1f} ms (not precompiled; time {} this session)", KindName(a_kind), a_name, a_ms,
					logN);
			else
				logger::info("[RuntimeCompile] {} \"{}\" {}: {:.1f} ms (time {} this session)", KindName(a_kind), a_name,
					a_when == When::kMenu ? "with the F11 menu open (a settings change)" : "for a diagnostic on demand", a_ms, logN);
		}
	}

	const char* KindName(Kind a_kind)
	{
		switch (a_kind) {
		case Kind::kFxc:
			return "fxc compile";
		case Kind::kDiskHit:
			return "cached shader";
		case Kind::kD3D11Create:
			return "D3D11 shader object";
		case Kind::kD3D12Pso:
			return "D3D12 pipeline state";
		case Kind::kD3D12RootSig:
			return "D3D12 root signature";
		case Kind::kEngineSync:
			return "engine shader (synchronous)";
		default:
			return "?";
		}
	}

	const char* WhenName(When a_when)
	{
		switch (a_when) {
		case When::kBoot:
			return "start-up";
		case When::kPrewarm:
			return "precompile";
		case When::kLoading:
			return "loading screen / main menu";
		case When::kBackground:
			return "background";
		case When::kMenu:
			return "F11 open";
		case When::kDiagnostic:
			return "diagnostic";
		case When::kVisible:
			return "visible frame";
		default:
			return "?";
		}
	}

	void SetMainThread() { g_mainThread.store(GetCurrentThreadId()); }
	void SetDataLoaded() { g_dataLoaded.store(true); }
	void SetLoadingProvider(bool (*a_provider)()) { g_loadingProvider.store(a_provider); }

	When ClassifyNow(bool a_diagnostic)
	{
		const DWORD main = g_mainThread.load(std::memory_order_relaxed);
		if (main != 0 && GetCurrentThreadId() != main)
			return When::kBackground;
		if (t_prewarm > 0)
			return When::kPrewarm;
		if (!g_dataLoaded.load(std::memory_order_relaxed))
			return When::kBoot;
		if (BehindLoadingScreen())
			return When::kLoading;
		if (globals::menu && globals::menu->IsEnabled)
			return When::kMenu;
		if (a_diagnostic)
			return When::kDiagnostic;
		return When::kVisible;
	}

	Scope::Scope(Kind a_kind, std::string_view a_name, bool a_diagnostic) :
		kind_(a_kind), name_(a_name), diagnostic_(a_diagnostic || t_nextDiagnostic), start_(Qpc())
	{
		t_nextDiagnostic = false;
	}

	Scope::~Scope()
	{
		if (cancelled_)
			return;
		Record(kind_, name_, QpcMs(Qpc() - start_), ClassifyNow(diagnostic_));
	}

	void Note(Kind a_kind, std::string_view a_name, double a_ms, bool a_diagnostic, bool a_forceBackground)
	{
		const bool diagnostic = a_diagnostic || t_nextDiagnostic;
		t_nextDiagnostic = false;
		Record(a_kind, a_name, a_ms, a_forceBackground ? When::kBackground : ClassifyNow(diagnostic));
	}

	PrewarmGuard::PrewarmGuard() { ++t_prewarm; }
	PrewarmGuard::~PrewarmGuard() { --t_prewarm; }

	void MarkNextDiagnostic() { t_nextDiagnostic = true; }

	void NotePsoWait(double a_ms, std::string_view a_what)
	{
		const When when = ClassifyNow(false);
		const bool visible = when == When::kVisible || when == When::kMenu;
		auto& s = S();
		{
			std::scoped_lock lock(s.mutex);
			s.psoWaitMs += a_ms;
			++s.psoWaits;
			s.frame.psoWaitMs += static_cast<float>(a_ms);
			if (visible) {
				s.psoWaitVisibleMs += a_ms;
				++s.psoWaitsVisible;
			}
		}
		if (visible)
			logger::warn("[RuntimeCompile] waited {:.1f} ms for {} on a {} (should have been ready behind a loading screen)", a_ms, a_what, WhenName(when));
		else
			logger::info("[RuntimeCompile] waited {:.1f} ms for {} ({})", a_ms, a_what, WhenName(when));
	}

	FrameCounts TakeFrame()
	{
		auto& s = S();
		std::scoped_lock lock(s.mutex);
		const FrameCounts f = s.frame;
		s.frame = {};
		return f;
	}

	std::string StatusLine(bool& o_warn)
	{
		auto& s = S();
		std::scoped_lock lock(s.mutex);
		auto total = [&](When a_when) {
			std::uint64_t n = 0;
			for (const auto c : s.count[static_cast<std::size_t>(a_when)])
				n += c;
			return n;
		};
		const std::uint64_t visible = total(When::kVisible);
		o_warn = visible > 0 || s.psoWaitsVisible > 0;
		std::string last = s.recentVisible.empty() ? std::string() :
		                                             std::format(" (last: {} \"{}\", {:.1f} ms)", KindName(s.recentVisible.back().kind), s.recentVisible.back().name,
														 s.recentVisible.back().ms);
		return std::format("Compiles on visible frames: {}{}, {:.0f} ms; with F11 open {}; diagnostics {}; background {}; start-up / precompile / loading {}; "
						   "waits for background pipelines {} ({:.0f} ms, {} on a visible frame)",
			visible, last, s.ms[static_cast<std::size_t>(When::kVisible)], total(When::kMenu), total(When::kDiagnostic), total(When::kBackground),
			total(When::kBoot) + total(When::kPrewarm) + total(When::kLoading), s.psoWaits, s.psoWaitMs, s.psoWaitsVisible);
	}

	std::string DescribeJson()
	{
		auto& s = S();
		std::scoped_lock lock(s.mutex);
		json j;
		for (std::size_t w = 0; w < kWhens; ++w) {
			json row;
			for (std::size_t k = 0; k < kKinds; ++k)
				row[KindName(static_cast<Kind>(k))] = s.count[w][k];
			row["ms"] = s.ms[w];
			j["by_when"][WhenName(static_cast<When>(w))] = row;
		}
		auto list = [](const std::deque<Recent>& a_list) {
			json a = json::array();
			for (const auto& r : a_list)
				a.push_back({ { "name", r.name }, { "kind", KindName(r.kind) }, { "ms", r.ms } });
			return a;
		};
		j["recent_visible"] = list(s.recentVisible);
		j["recent_menu"] = list(s.recentMenu);
		j["pso_waits"] = s.psoWaits;
		j["pso_wait_ms"] = s.psoWaitMs;
		j["pso_waits_visible"] = s.psoWaitsVisible;
		j["pso_wait_visible_ms"] = s.psoWaitVisibleMs;
		return j.dump();
	}

	void RegisterProgress(std::string a_label, std::function<std::pair<std::uint32_t, std::uint32_t>()> a_source)
	{
		auto& s = S();
		std::scoped_lock lock(s.mutex);
		s.progress.emplace_back(std::move(a_label), std::move(a_source));
	}

	void ForEachRunningProgress(const std::function<void(const std::string&, std::uint32_t, std::uint32_t)>& a_line)
	{
		std::vector<std::pair<std::string, std::function<std::pair<std::uint32_t, std::uint32_t>()>>> sources;
		{
			auto& s = S();
			std::scoped_lock lock(s.mutex);
			sources = s.progress;
		}
		for (const auto& [label, source] : sources) {
			const auto [done, total] = source();
			if (total != 0 && done < total)
				a_line(label, done, total);
		}
	}
}
