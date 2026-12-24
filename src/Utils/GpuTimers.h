#pragma once

#include <d3d11.h>
#include <functional>
#include <string>
#include <string_view>
#include <winrt/base.h>

#include "Utils/DetailTiming.h"
#include "Utils/FrameTrace.h"
#include "Utils/Game.h"

namespace Util
{
	/**
	 * @brief GPU pass timing buckets shown as their own rows in the Performance Overlay.
	 *
	 * Each bucket covers one of Community Shaders' own compute-pass groups whose GPU cost
	 * previously landed in the overlay's "Other" residual. The SVGF and REBLUR buckets are
	 * deliberately separate so the two denoisers can be compared directly while switching
	 * the SSRT Denoiser dropdown.
	 */
	enum class GpuBucket : int
	{
		// (batch 11, item B2) The former single SSRTTrace row, split four ways. It was one bucket
		// accumulating four disjoint stretches of the frame, which made "SSRT costs N ms" the only
		// answer it could give -- and the question people actually have is how that N divides
		// between the diffuse and the specular chain, because those have independent toggles.
		SSRTDepthPyramid = 0,    // SSRT prepass: depth linearise + Hi-Z pyramid build
		SSRTTraceDiffuse,        // diffuse ray march (and the SHARC update/resolve when built in)
		SSRTSparseResolve,       // (batch 12) sparse sampling: half-res / checkerboard resolve back to full resolution
		SSRTTraceSpecular,       // specular prepare-color + specular ray march
		SSRTComposite,           // diffuse composite, including the full-res 7x7 confidence window
		SSRTSvgf,                // hand-written SVGF: temporal + variance + a-trous (diffuse and specular)
		SSRTReblur,              // NRD REBLUR dispatches + back-end unpack (diffuse and specular)
		SSRTConfidenceFilter,    // reinjection confidence: quarter-res downsample + separable blur + upsample
		NRDGuides,               // (batch 11, item B1) NRD::PrepareGuides: viewZ + normal/roughness + MV copy
		SSGI,                    // Screen Space GI compute chain (excluding Contact AO)
		SSGIContactAO,           // SSGI Contact AO pass
		PhysicalSkyShadowAccum,  // Physical Sky aerial-perspective shadow accumulation
		PhysicalSkyLuts,         // Physical Sky transmittance / multiscatter / sky-view / aerial LUTs
		SkylightingHeightMap,    // Skylighting height-map geometry depth pass
		SkylightingProbes,       // Skylighting probe volume update
		TerrainBlending,         // Terrain Blending clear + blend CS + depth copy + blended passes
		SSPLS,                   // (45) unused: the SSPLS PrepareDepth chain was removed (kept so later indices do not move)
		PostProcessing,          // whole post-processing chain (pre-upscale and pre-tonemap legs)
		SubsurfaceScattering,    // Separable / Burley SSS blur chain and composite
		LightLimitFix,           // cluster building + light culling
		VolumetricLighting,      // generate + raymarch + both blur passes
		DynamicCubemaps,         // capture / inferrence / irradiance convolution round-robin
		GrassOptimizations,      // grass cell uploads + Hi-Z pyramid + per-instance cull dispatches
		VariableRateShading,     // shading-rate image build + per-tile scene analysis (+ debug tint)
		NeuralRendering,         // (batch 38a) DLSS Neural Rendering: guide prep, copies, cross-device wait, the network
		// (batch 38, part B) Split out of their parent rows so the new passes show their own cost.
		SubsurfaceScatteringPrepass,  // SSS upgrade: albedo-removal pre-pass
		LocalExposure,                // Post Processing > Local Exposure (taken out of the Post Processing row)
		VolumetricFogNear,       // (batch 38) volumetric fog near grid; (47f) its light scattering pass only
		VolumetricFogFar,        // (batch 38) volumetric fog far grid; (47f) its light scattering pass only
		VolumetricShadows,       // (batch 38) sun VSM for smoke and effects: downsample + 11x11 blur
		SnowTrails,              // (batch 39) Dynamic Snow footprint map: scroll clear + refill + prints
		// (batch 42a) Neural Rendering split three ways on the D3D11 timeline (the Batch 38 path):
		// NeuralRendering above keeps "prepare" (guides, colour copy, tone curve, downscale), these
		// two take the network (its D3D12 submission, as the D3D11 queue waits for it) and the
		// finalize (upsample of the edit, tone statistics, copy back). Disjoint, so the rows add up.
		NeuralRenderingModel,
		NeuralRenderingFinalize,
		// (batch 43) Native HDR output: scene encode / SDR resolve at UI start + the final composite before Present.
		HDROutput,
		// (44e) Post-processing effects with their own rows (taken out of the Post Processing row), and the
		// game's own HDR downsample / adaptation / bloom.
		PPAutoExposure,
		PPBloom,
		PPColorGrading,
		PPFinalCopy,
		VanillaHDR,
		// (45) Ray Tracing (prototype): depth copy, the wait for the D3D12 trace, and the shadow mask combine.
		RayTracing,
		// Grass culling submission (every bucket's cull dispatch + LOD count copies), taken out of GrassOptimizations.
		GrassCulling,
		// (45 SSS) Screen Space Shadows (sun contact shadows): ray march + edge smoothing.
		ScreenSpaceShadows,
		// (45k) Ray Tracing shadow denoiser (Penumbra): tile classification + the two spatial passes.
		// (45l) Now the tile pass only; the filter, SIGMA, the combine and the wait for the trace have their own rows.
		RayTracingDenoise,
		RayTracingDenoiseFilter,
		RayTracingSigma,
		RayTracingCombine,
		RayTracingSync,
		// (46b) Ray-traced point-light shadows: their denoiser (the trace itself is on the D3D12 queue, inside RT Wait for Trace).
		RayTracingPointDenoise,
		// (46f) RTAO: the D3D11 filter (1/4-resolution bilateral + clamped history) and composite; the wait for its second fence.
		RayTracingAO,
		RayTracingAOSync,
		// (46m) Split Trace Sync: the wait for the point lights (the sun's part stays in RayTracingSync).
		RayTracingSyncPoint,
		// (47f) Volumetric fog split per pass (for 47g). VolumetricFogNear / VolumetricFogFar above are now the light
		// scattering pass of each grid only; these take the rest (near + far intervals in one bucket each).
		VolumetricFogDepth,      // conservative depth (both grids)
		VolumetricFogMaterial,   // medium set-up (both grids)
		VolumetricFogIntegrate,  // integration along the view rays (both grids)
		VolumetricFogHistory,    // the temporal history copies (light scattering + conservative depth)
		// (47j) Point Light Shadows on Water: WaterPrepCS (the depth copy after the water and the water distance pass).
		RayTracingWaterPrep,
		// (47l) RTAO: Smooth Normals: AONormalPrepCS (right before PrepareCS).
		RayTracingAONormalPrep,
		// (48d) RT reflections: the game queue's wait for the reflection list (third fence) right before the SSRT specular ray march.
		RayTracingReflectSync,
		// (48g) RT reflections: ReflectShadeCS (the hits' shaded colours, right before the SSRT specular ray march).
		RayTracingReflectShade,
		// (53b) Volumetric Shadows: Soft Sun Shadows by Blocker Distance (tiles + blocker search, the two blur passes, upsample + copy).
		SoftSunShadows,
		// (53h) RT reflections: RT Smoothing (ssrt_rt_smooth.hlsl pass A + pass B, right before the SSRT specular ray march).
		RayTracingReflectSmooth,
		// (53aa) Ray-traced point-light shadows: the Penumbra v2 Stab pass, the Fix pass (with the 53w copies), the Remainder Ray denoiser (all
		// outside RayTracingPointDenoise, which keeps the tiles, the tap pack and the main pass).
		RayTracingPointStab,
		RayTracingPointFix,
		RayTracingPointRemainder,
		// (S4) The visibility contract's D1 record translation (ContractForwardCS).
		RayTracingContractTranslate,
		// (R8) New Rules: Fog This Frame: the game queue's wait for the fog list (right before the volumetric fog reads it, and before a water draw
		// when the fog did not wait); Water This Frame: the water surface pass (vertex copies + draw, in Ray Tracing's prepass).
		RayTracingFogSync,
		RayTracingWaterSurface,
		// (R6) New Rules: Light Selection: AONormalPrepCS RT_LAMP_NORMAL (right before PrepareCS).
		RayTracingLampNormal,
		Count
	};

	/**
	 * @brief D3D11 timestamp-query pass timer feeding the Performance Overlay.
	 *
	 * Render-thread only (all methods must be called on the thread that owns the D3D11
	 * immediate context, which is where every feature pass and the overlay itself run).
	 *
	 * Design constraints honoured here:
	 * - Results are read back 1..kFramesInFlight-1 frames later with non-blocking GetData
	 *   (D3D11_ASYNC_GETDATA_DONOTFLUSH); there is never a synchronous wait.
	 * - Every interval is a complete disjoint-begin / t0 / t1 / disjoint-end quadruple, and
	 *   frames whose disjoint query reports Disjoint are dropped instead of folded in.
	 * - Begin/End become no-ops while the overlay (or its draw-call table) is hidden, so
	 *   normal gameplay pays nothing for the queries.
	 * - A bucket whose passes stop running (e.g. switching the Denoiser dropdown away from
	 *   SVGF) decays and drops out of the overlay after kActiveTimeoutFrames frames.
	 */
	class GpuPassTimers
	{
	public:
		static GpuPassTimers* GetSingleton();

		/**
		 * @brief Opens a timing interval for a bucket around GPU work.
		 *
		 * May be called several times per frame per bucket (e.g. diffuse and specular legs);
		 * the intervals accumulate into one per-frame sample. Unbalanced calls are ignored.
		 */
		void Begin(GpuBucket a_bucket);

		/**
		 * @brief Closes the interval opened by the matching Begin. Safe to call even if the
		 * matching Begin was suppressed (it is then a no-op), so gate flips mid-frame cannot
		 * leave a query pair dangling.
		 */
		void End(GpuBucket a_bucket);

		/// @brief One row's worth of bucket state, as handed to ForEachActiveBucket.
		struct BucketReport
		{
			const char* label;
			int rowId;
			float smoothedMs;
			/// Timing intervals folded into the most recently collected frame sample. This
			/// is what replaces the meaningless "Draw Calls" / "Cost/Call" columns for GPU
			/// rows: a bucket can measure several disjoint stretches of one frame (SSRT
			/// Trace has four, Volumetric Lighting four), and the row is their sum.
			int intervalsPerFrame;
			const char* tooltip;
		};

		/**
		 * @brief Iterates buckets that reported GPU work within the activity timeout.
		 */
		void ForEachActiveBucket(const std::function<void(const BucketReport&)>& a_callback);

		/// @brief (batch 42a) A bucket's smoothed GPU time, or 0 while it has no recent sample (the
		/// overlay's table is hidden, or its passes stopped). For the F12 JSON and the feature menus.
		float SmoothedMs(GpuBucket a_bucket) const;
		/// (45k) The bucket's last collected sample (ms, a few frames old); -1 without a recent one. For the F7 trace.
		float LastSampleMs(GpuBucket a_bucket) const;
		/// (47q) As LastSampleMs, but -1 unless the bucket's pass ran this frame or the one before (a pass switched off reads -1 at once).
		float LastSampleMsIfRan(GpuBucket a_bucket) const;

		/**
		 * @brief Releases every query and clears all smoothing/pending state.
		 *
		 * Timestamp queries belong to the D3D11 device that created them; using them on a
		 * new device is a debug-layer error at best. Begin() detects a device change and
		 * calls this automatically, so no external wiring is required, but it is public so
		 * a device-lost or render-target rebuild path can also call it explicitly.
		 * Render-thread only, like everything else here.
		 */
		void Reset();

		/**
		 * @brief True while a pass interval (and therefore a disjoint query) is open.
		 *
		 * D3D11 forbids nesting queries, so GpuFrameTimer asks before opening its own
		 * disjoint window. Through the public API this can only be false at Present -
		 * every Begin is matched by an End earlier in the frame - but "cannot happen"
		 * is not a guarantee, and the failure mode without the check is a debug-layer
		 * error plus garbage timings rather than one missing sample.
		 */
		bool HasOpenInterval() const { return openBucket >= 0; }

		/// @brief (54h) Creates a few of the queries every bucket will need, so switching the timers on (F7, F12) costs no visible
		/// frame. Call once per Present; returns true once the first interval of every bucket exists.
		bool Prewarm(int a_queries);

		// Overlay row ids for GPU buckets: kRowIdBase + bucket index. Chosen well above the
		// RE::BSShader::Type range so they can never collide with the per-shader rows and so
		// magic_enum::enum_cast<RE::BSShader::Type> rejects them (no toggle handling).
		static constexpr int kRowIdBase = 100;

	private:
		static constexpr int kFramesInFlight = 5;  // readback latency budget in frames
		// Begin/End pairs one bucket may accumulate per frame. The busiest bucket needs 4
		// (Volumetric Lighting: generate + raymarch + both blurs). SSRT used to need 4 as well;
		// batch 11 item B2 split that bucket into the four stretches it was summing, so each of
		// those now opens exactly one interval. VR does NOT double these: the eyes
		// are packed double-wide or into an array and handled by the same host dispatch,
		// so it is the dispatch extent that grows, not the number of intervals. 12 leaves
		// headroom instead of silently dropping intervals; each unused slot is a null
		// pointer, so the spare capacity costs nothing at runtime.
		static constexpr int kMaxIntervalsPerFrame = 12;
		static constexpr int kActiveTimeoutFrames = 60;  // hide a bucket ~1s after its passes stop
		static constexpr float kSmoothingOld = 0.95f;    // decay of an idle bucket

		struct Interval
		{
			winrt::com_ptr<ID3D11Query> disjoint;
			winrt::com_ptr<ID3D11Query> start;
			winrt::com_ptr<ID3D11Query> end;
			uint64_t traceFrame = 0;  // (46n) EngineTiming::FrameId() at Begin: the trace row the GPU time belongs to
		};

		struct FrameSlot
		{
			Interval intervals[kMaxIntervalsPerFrame];
			int used = 0;         // intervals issued for this frame
			bool pending = false;  // queries issued, result not yet folded in
		};

		struct Bucket
		{
			FrameSlot slots[kFramesInFlight];
			float smoothedMs = 0.0f;
			uint64_t lastActiveFrame = 0;
			int openInterval = -1;      // interval index while between Begin and End, else -1
			int lastSampleIntervals = 0;  // intervals in the most recently collected sample
			bool everActive = false;
			// True once at least one frame's queries actually came back. Without this a
			// bucket whose queries never resolve (disjoint every frame, a driver that
			// refuses the query, a Begin/End pair around no GPU work at all) sat in the
			// table showing a permanent 0 ms, which reads as a broken measurement. No
			// sample means no row.
			bool hasSample = false;
			float lastSampleMs = -1.0f;  // (45k)
			DetailTiming::Average average;  // (54h)
		};

		enum class SlotStatus
		{
			NotReady,
			Ready,
			Invalid
		};

		bool OverlayWantsTimings() const;
		void AdvanceFrameIfNew();
		/// a_outIntervalMs (optional, kMaxIntervalsPerFrame entries): each interval's ms (46n, for the trace).
		SlotStatus TryCollectSlot(FrameSlot& a_slot, float& a_outMs, float* a_outIntervalMs = nullptr) const;
		bool EnsureQueries(Interval& a_interval) const;

		Bucket buckets[static_cast<int>(GpuBucket::Count)];
		Util::FrameChecker frameChecker;
		uint64_t frameIndex = 0;
		int writeSlot = 0;
		// Device that created the currently held queries. A query may only be used with the
		// device that created it, so a device swap must release everything.
		ID3D11Device* queryDevice = nullptr;
		// Bucket currently between Begin and End, or -1. D3D11 queries must not be nested,
		// so while one interval is open no other bucket may open one. Buckets are placed
		// around disjoint stretches of the frame, so this never actually rejects work; it
		// exists so a future call site in an unexpected place degrades into a missing
		// sample instead of a debug-layer error and garbage timings.
		int openBucket = -1;
		uint32_t lastAdvanceFrame = 0;  // (54h) State::frameCount of the last AdvanceFrameIfNew that did something
		int prewarmed = 0;              // (54h) bucket x slot pairs whose first interval exists
	};

	/**
	 * @brief Whole-frame GPU timeline instrumentation: the frame-spanning timestamp pair.
	 *
	 * GpuPassTimers only ever sees Community Shaders' own passes, so the overlay could only
	 * ever say "GPU >= sum of our buckets". Everything else on the GPU - the engine's own
	 * draws, DLSS super resolution and DLSS-G frame generation (both inside Streamline /
	 * driver code we do not hook) - had no row anywhere. This class supplies the missing
	 * denominator by putting two timestamps per frame on the GPU timeline, both issued from
	 * the one place that is guaranteed to run exactly once per presented frame: the
	 * IDXGISwapChain::Present hook.
	 *
	 *     MarkPresentBegin()  -> ts_begin, issued immediately before the real Present
	 *     MarkPresentEnd()    -> ts_end,   issued immediately after the real Present returns
	 *
	 * From ts_begin(n), ts_end(n) and the previous frame's pair, three quantities follow,
	 * and they are additive by construction (see Report):
	 *
	 *     frameElapsedMs  = ts_begin(n)   - ts_begin(n-1)
	 *     presentSpanMs   = ts_end(n-1)   - ts_begin(n-1)
	 *     workSpanMs      = ts_begin(n)   - ts_end(n-1)
	 *
	 * What these are NOT: GPU busy time. A GPU timestamp is a reading of the GPU's clock,
	 * and that clock keeps running while the GPU has nothing to do, so a frame-spanning
	 * pair measures *elapsed* GPU time and in steady state simply reproduces wall-clock
	 * frame time. That is exactly why the pair is only useful together with the split: it
	 * is the split point (the Present call) that carries the information, because
	 * everything the frame submitted lands on one side of it and the flip, the frame-rate
	 * pacing and any other-queue work land on the other.
	 *
	 * Design constraints honoured here:
	 * - No disjoint query is ever nested. D3D11 forbids nesting queries, and GpuPassTimers
	 *   opens a disjoint query around each of our passes; a disjoint query spanning the
	 *   whole frame would contain those. Instead each marker gets its own degenerate
	 *   disjoint window (Begin, End(timestamp), End) at a point in the frame where no pass
	 *   interval is open. Timestamp queries themselves are not restricted this way, which
	 *   is what makes the frame-spanning pair possible at all.
	 * - Because a degenerate disjoint window cannot report a clock change that happens
	 *   later in the frame, validity is established by requiring the reported Frequency to
	 *   be identical at both markers and across the two frames a sample spans, plus a
	 *   sanity band on the result. A frequency change is precisely the event the Disjoint
	 *   flag exists to catch, so this is the same check applied across the real interval
	 *   rather than across a zero-length one.
	 * - Results are read back with non-blocking GetData (D3D11_ASYNC_GETDATA_DONOTFLUSH)
	 *   out of a kFramesInFlight ring, so there is never a synchronous wait, and a slot
	 *   whose result did not arrive within the budget is dropped rather than stalled on.
	 * - Both entry points return immediately while the overlay's pass table is hidden, so
	 *   normal gameplay pays a single boolean check and creates no queries at all.
	 *
	 * Render-thread only, like GpuPassTimers.
	 */
	class GpuFrameTimer
	{
	public:
		static GpuFrameTimer* GetSingleton();

		/// @brief Issues this frame's first marker. Call immediately before the real Present.
		void MarkPresentBegin();

		/// @brief Issues this frame's second marker. Call immediately after the real Present
		///        returns. A no-op if MarkPresentBegin was suppressed, so a gate flip in
		///        between cannot leave a marker unpaired.
		void MarkPresentEnd();

		/**
		 * @brief The three spans, smoothed. All three are elapsed GPU clock, not busy time.
		 *
		 * By construction frameElapsedMs == workSpanMs + presentSpanMs for every raw
		 * sample, and the same smoothing is applied to all three, so the identity survives
		 * smoothing and the overlay can present them as an additive breakdown.
		 */
		struct Report
		{
			/// False until at least one sample has been collected; the overlay then shows
			/// no rows at all rather than a row of zeros.
			bool hasSample = false;
			/// Present-to-present elapsed GPU clock. Tracks wall-clock frame time.
			float frameElapsedMs = 0.0f;
			/// Elapsed GPU clock from the end of the previous Present to the start of this
			/// one: everything the engine, Community Shaders and DLSS super resolution
			/// submitted for the frame, plus any GPU idle inside the frame.
			float workSpanMs = 0.0f;
			/// Elapsed GPU clock across the Present call itself: the flip, vsync or
			/// frame-limiter pacing, DLSS-G frame generation on its own queue, and GPU
			/// idle while the CPU is blocked.
			float presentSpanMs = 0.0f;
		};

		Report Get() const;

		/// @brief (44e) Index of the frame whose markers MarkPresentBegin last issued (for the frame trace).
		uint64_t CurrentFrameIndex() const { return frameIndex; }

		/// @brief Releases every query and clears all state. Called automatically on a
		///        device change, like GpuPassTimers::Reset().
		void Reset();

	private:
		static constexpr int kFramesInFlight = 5;
		// Sanity band on a raw sample, in milliseconds. Anything outside it is a clock
		// artefact, a wrapped counter or a paused/alt-tabbed frame, not a measurement: a
		// GPU frame under 0.05 ms means a 20000 fps frame and over 2000 ms means the game
		// was not rendering. Dropping those keeps a single bad frame out of the average.
		static constexpr double kMinPlausibleMs = 0.05;
		static constexpr double kMaxPlausibleMs = 2000.0;

		struct Slot
		{
			winrt::com_ptr<ID3D11Query> disjointBegin;
			winrt::com_ptr<ID3D11Query> disjointEnd;
			winrt::com_ptr<ID3D11Query> timestampBegin;
			winrt::com_ptr<ID3D11Query> timestampEnd;
			uint64_t frameIndex = 0;
			bool pending = false;  // both markers issued, result not yet folded in
		};

		enum class SlotStatus
		{
			NotReady,
			Ready,
			Invalid
		};

		/// One collected frame's raw readings, kept so the next frame's sample can span the
		/// Present boundary.
		struct Previous
		{
			bool valid = false;
			uint64_t frameIndex = 0;
			UINT64 beginTicks = 0;
			UINT64 endTicks = 0;
			UINT64 frequency = 0;
		};

		bool OverlayWantsTimings() const;
		bool EnsureQueries(Slot& a_slot) const;
		void Collect();
		SlotStatus TryReadSlot(Slot& a_slot, UINT64& a_outBegin, UINT64& a_outEnd, UINT64& a_outFrequency) const;

		Slot slots[kFramesInFlight];
		Previous previous;
		uint64_t frameIndex = 0;
		int writeSlot = 0;
		int openSlot = -1;  // slot whose begin marker is issued but whose end marker is not
		ID3D11Device* queryDevice = nullptr;

		float smoothedFrameElapsedMs = 0.0f;
		float smoothedWorkSpanMs = 0.0f;
		float smoothedPresentSpanMs = 0.0f;
		bool hasSample = false;
		DetailTiming::Average average;  // (54h)
	};

	/**
	 * @brief Wall-clock (QueryPerformanceCounter) timing of Community Shaders' own CPU work.
	 *
	 * The overlay's CPU table attributes frame time by BSShader type, and it does so by
	 * charging the interval between two consecutive engine draw calls to whichever shader
	 * type is drawing. That means our own CPU cost - building constant buffers, binding
	 * resources, issuing dispatches - was never in the "Other" residual at all: it was
	 * silently folded into whichever shader type happened to draw next.
	 *
	 * This timer measures those stretches explicitly, and State::Debug() subtracts them
	 * from the interval it is about to charge to a shader type. The result is an additive
	 * breakdown:
	 *
	 *     sum(shader types) + our CPU buckets + Present/wait + Engine (untracked)
	 *         == wall-clock frame time
	 *
	 * Same clock and same 0.95/0.05 smoothing as the shader-type buckets, stepped once per
	 * frame on the same frame counter, so the identity survives smoothing.
	 *
	 * Render-thread only (every call site is on the thread owning the immediate context).
	 * Every entry point is a no-op while the overlay's draw-call table is hidden, so normal
	 * gameplay pays nothing.
	 */
	class CpuPassTimers
	{
	public:
		static CpuPassTimers* GetSingleton();

		/**
		 * @brief Opens an interval attributed to a named bucket.
		 *
		 * @param a_key Stable identifier; a Feature's short name, or one of the
		 *              orchestration keys used in Deferred.cpp. The overlay label and
		 *              tooltip are looked up from it (see kCpuBucketDocs), falling back to
		 *              the key itself so a new call site never needs a table edit to work.
		 *
		 * Nested intervals are absorbed into the outermost one rather than double counted,
		 * so wrapping a call that internally wraps another is safe.
		 */
		void Begin(std::string_view a_key);

		/// @brief Closes the interval opened by the matching Begin. Unbalanced calls are ignored.
		void End(std::string_view a_key);

		/// @brief Brackets the real Present call, i.e. the time the CPU spends blocked
		///        waiting on the GPU, on vsync, or on a frame-rate limiter.
		void BeginPresentWait();
		void EndPresentWait();

		struct Report
		{
			const char* label;
			int rowId;
			float smoothedMs;
			int callsPerFrame;  ///< intervals this bucket recorded in the last completed frame
			const char* tooltip;
		};

		/// @brief Iterates feature buckets with a non-trivial cost. Present/wait is excluded
		///        (it gets its own summary row) and so is anything under kVisibleThresholdMs,
		///        so a feature that is switched off leaves no row behind instead of showing 0.
		void ForEachActiveBucket(const std::function<void(const Report&)>& a_callback);

		/**
		 * @brief Milliseconds accumulated in instrumented buckets since this frame started.
		 *
		 * State::Debug() takes the delta of this between two draw calls and removes it from
		 * the interval it charges to a shader type; that is what keeps our CPU cost out of
		 * the shader rows so it can be reported on its own.
		 */
		float GetFrameAccountedMs();

		/// @brief (45j) The a_count costliest buckets of the frame in progress (or the last completed
		/// one), "key:ms;..." over 0.3 ms, for the F7 trace; empty while nothing is timed.
		std::string TopOfCurrentFrame(int a_count) const;

		/// @brief (54h) Every bucket of the last completed frame, unsmoothed: "key=ms/calls;..." and their sum, for the F7 trace.
		/// Call after the frame was folded (BeginPresentWait does it). -1 and empty while the first frame is not complete.
		std::string LastFrameText(float& o_totalMs) const;

		/// @brief Smoothed CPU time blocked in Present (GPU wait / vsync / frame limiter).
		float GetPresentWaitMs();

		/// @brief Smoothed sum of all feature buckets, including ones too small to get a row.
		float GetFeatureTotalMs();

		void Reset();

		// Overlay row ids for CPU buckets. Above the GPU bucket range (100..115) and far
		// outside RE::BSShader::Type, so magic_enum::enum_cast rejects them and no toggle
		// handling can ever fire on one.
		static constexpr int kRowIdBase = 200;

	private:
		static constexpr int kMaxBuckets = 48;
		static constexpr int kActiveTimeoutFrames = 60;
		// Below this a row is noise, not information: it is the cost of a few binds that
		// rounds to nothing, or a feature whose Prepass is an early return. Hiding it is
		// what makes "this row is 0 ms" impossible - a bucket either has a real number or
		// no row at all.
		static constexpr float kVisibleThresholdMs = 0.005f;

		struct Bucket
		{
			std::string key;
			const char* label = nullptr;
			const char* tooltip = nullptr;
			double frameMs = 0.0;
			int frameCalls = 0;
			double lastFrameMs = 0.0;  // (45j) the last completed frame, unsmoothed
			float smoothedMs = 0.0f;
			int lastFrameCalls = 0;
			uint64_t lastActiveFrame = 0;
			bool inUse = false;
			bool everActive = false;
		};

		bool WantsTimings() const;
		void AdvanceFrameIfNew();
		int Acquire(std::string_view a_key);
		int64_t Now() const;

		Bucket buckets[kMaxBuckets];
		Util::FrameChecker frameChecker;
		uint64_t frameIndex = 0;
		int64_t frequency = 0;

		double frameAccountedMs = 0.0;

		// Present/wait is kept out of the bucket array: it is not a feature, it is the
		// opposite of one (time the CPU is doing nothing), and it needs its own row.
		double presentWaitFrameMs = 0.0;
		float presentWaitSmoothedMs = 0.0f;
		int64_t presentWaitStart = 0;

		uint32_t lastAdvanceFrame = 0;  // (54h)
		DetailTiming::Average average;  // not started: the frame in progress is the first one

		int openBucket = -1;
		int openDepth = 0;
		int64_t openStart = 0;
	};

	/// @brief RAII wrapper for CpuPassTimers. The key must outlive the scope.
	struct CpuPassScope
	{
		explicit CpuPassScope(std::string_view a_key) :
			key(a_key)
		{
			Util::FrameTrace::PushVramScope(key);  // (46q) VRAM per feature
			CpuPassTimers::GetSingleton()->Begin(key);
		}
		~CpuPassScope() {
			CpuPassTimers::GetSingleton()->End(key);
			Util::FrameTrace::PopVramScope();
		}

		CpuPassScope(const CpuPassScope&) = delete;
		CpuPassScope& operator=(const CpuPassScope&) = delete;

	private:
		std::string_view key;
	};
}
