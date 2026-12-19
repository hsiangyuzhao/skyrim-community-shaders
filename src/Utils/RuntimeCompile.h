#pragma once

// (54o) One record of every runtime shader compile and pipeline creation, whatever feature asks for it.
//
// Precedents: UE's PSO precaching and FShaderPipelineCache (compile what a run uses before it is drawn, record the misses with a counter
// and a log line: r.PSOPrecache.*, r.ShaderPipelineCache.*), Microsoft's D3D12 guidance (create pipeline states early and off the render
// thread), NVIDIA "DX12 Do's and Don'ts" (never create a PSO on a frame that is shown). Every site goes through one of the six hooks:
// Util::CompileShader, AsyncComputeShader's creation, the ray tracer's CreatePso / CreateRootSig, NRD's pipeline creation, the engine
// shader cache's synchronous miss and the wait for the background pipelines. A compile on a visible gameplay frame is never silent:
// a warn line, an F7 column, an F12 section and a status line under F11 > Advanced > Statistics.
//
// Not included by any shader; no SharedData change.

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace Util::RuntimeCompile
{
	enum class Kind : std::uint8_t
	{
		kFxc,          // Util::CompileShader compiled from source (fxc)
		kDiskHit,      // Util::CompileShader from its disk cache (the D3D11 object still costs the driver)
		kD3D11Create,  // a D3D11 object from precompiled bytecode (NRD, a background compile's object)
		kD3D12Pso,     // a D3D12 compute pipeline state
		kD3D12RootSig, // a D3D12 root signature
		kEngineSync,   // the engine shader cache compiled a permutation synchronously (Enable Async off)
		kCount
	};

	enum class When : std::uint8_t
	{
		kBoot,        // before the game data was loaded (start-up)
		kPrewarm,     // inside a precompile (main menu, loading-screen top-up)
		kLoading,     // a loading screen or the main menu
		kBackground,  // a worker thread (never blocks a frame)
		kMenu,        // with the F11 menu open (a settings change by the user: allowed, counted)
		kDiagnostic,  // a diagnostic on demand (debug views, captures)
		kVisible,     // a visible gameplay frame: the miss the precompile exists to prevent
		kCount
	};

	[[nodiscard]] const char* KindName(Kind a_kind);
	[[nodiscard]] const char* WhenName(When a_when);

	/// The main (render) thread; called once at plugin load and again at kDataLoaded (same thread).
	void SetMainThread();
	/// The game data is loaded: from now on nothing counts as Boot.
	void SetDataLoaded();
	/// An extra "behind a loading screen" test (the ray tracer's loading phase and black screen); null = only the menus count.
	void SetLoadingProvider(bool (*a_provider)());

	/// Times one compile / creation and records it when it ends. a_diagnostic: the caller knows it is a diagnostic on demand.
	class Scope
	{
	public:
		Scope(Kind a_kind, std::string_view a_name, bool a_diagnostic = false);
		~Scope();
		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;
		void SetKind(Kind a_kind) { kind_ = a_kind; }
		void Cancel() { cancelled_ = true; }  // nothing was compiled after all

	private:
		Kind kind_;
		std::string name_;
		bool diagnostic_;
		bool cancelled_ = false;
		std::int64_t start_;
	};

	/// A record after the fact (the time measured elsewhere). a_forceBackground: the work ran on a worker even though it is reported here.
	void Note(Kind a_kind, std::string_view a_name, double a_ms, bool a_diagnostic = false, bool a_forceBackground = false);

	/// The calling thread is inside a precompile until the guard ends (thread-local; nests).
	class PrewarmGuard
	{
	public:
		PrewarmGuard();
		~PrewarmGuard();
		PrewarmGuard(const PrewarmGuard&) = delete;
		PrewarmGuard& operator=(const PrewarmGuard&) = delete;
	};

	/// The next Scope / Note on this thread is a diagnostic (the ray tracer's getters mark their diagnostic keys this way).
	void MarkNextDiagnostic();

	/// The render thread waited for background pipelines / shaders (a_visible: on a visible gameplay frame).
	void NotePsoWait(double a_ms, std::string_view a_what);

	/// Classifies the current moment for a compile on the calling thread (also for callers with their own counters).
	[[nodiscard]] When ClassifyNow(bool a_diagnostic);

	/// Per frame (F7): taken and reset once per frame by the frame trace, recorded or not.
	struct FrameCounts
	{
		std::uint32_t visN = 0, menuN = 0, diagN = 0, bgN = 0;
		float visMs = 0.0f, menuMs = 0.0f, psoWaitMs = 0.0f;
	};
	FrameCounts TakeFrame();

	/// The status line (F11 > Advanced > Statistics); a_warn: something compiled on a visible frame.
	std::string StatusLine(bool& o_warn);
	/// The F12 section (JSON text of an object).
	std::string DescribeJson();

	/// (54o) Progress lines in the shader compilation overlay ("Utility shaders x / y", "Ray tracing pipelines x / y"): a source returns
	/// done / total (total 0 = nothing to show). Render thread.
	void RegisterProgress(std::string a_label, std::function<std::pair<std::uint32_t, std::uint32_t>()> a_source);
	/// Calls a_line(label, done, total) for each source that is still running (done < total).
	void ForEachRunningProgress(const std::function<void(const std::string&, std::uint32_t, std::uint32_t)>& a_line);
}
