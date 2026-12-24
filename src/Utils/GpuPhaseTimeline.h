#pragma once

#include <array>
#include <cstdint>
#include <d3d11.h>
#include <string>
#include <vector>
#include <winrt/base.h>

#include "Utils/DetailTiming.h"
#include "Utils/LightShadowWindow.h"

namespace RE
{
	class BSShader;
	class BSShadowLight;
}

namespace Util
{
	/**
	 * @brief (batch 36, item 0) The rows of the overlay's "Engine passes (GPU)" table.
	 *
	 * Every GPU microsecond between two Presents is billed to exactly one of these, so the
	 * rows add up to the frame. Order here is display order inside each group; the overlay
	 * owns the grouping.
	 */
	enum class GpuPhase : uint8_t
	{
		Untracked = 0,  // nothing below covers it

		// Shadows. (batch 37a) Identified by the shadow map a draw goes to (target + slice), not
		// by the order the draws arrive in. One call of the directional light renders the
		// god-ray maps, then the sun cascades, then the character (focus) maps.
		ShadowGodRay1,  // volumetric-lighting shadow map, cascade 1 (target 3, slice 0)
		ShadowGodRay2,
		ShadowGodRay3,
		ShadowSun1,  // sun shadow map, cascade 1 = nearest (target 2, slice 0)
		ShadowSun2,
		ShadowSun3,
		ShadowFocus,        // character (focus) shadow maps of the directional light (target 4)
		ShadowLocalLights,  // spot + omni (torches, lamps, magic lights)
		ShadowMask,         // the full-screen passes that apply shadow maps to the screen
		ShadowOther,        // shadow pass work outside the per-light calls

		// Main view, before the world
		WaterPrep,     // engine water work before the main view (reflections, ripples)
		DepthPrepass,  // engine depth-only prepass; (batch 39) the draws no row below claims, and clears
		// (batch 39, item 2) The depth prepass split per draw, by the object being drawn.
		DepthTerrain,
		DepthObjects,
		DepthCharacters,
		DepthTrees,
		DepthGrass,
		DepthLODLand,
		DepthLODObjects,
		DepthLODTrees,

		// Opaque G-buffer pass (Deferred::StartDeferred -> EndDeferred), split per draw
		OpaqueTerrain,
		OpaqueObjects,
		OpaqueCharacters,
		OpaqueTrees,
		OpaqueGrass,
		OpaqueDistant,  // terrain / object / tree LOD
		OpaqueOther,    // decals, effect meshes, anything else drawn in the opaque pass

		// Rest of RenderWorld, split per draw
		Sky,
		Water,
		Transparent,  // alpha-blended objects, effects, particles
		WorldOther,   // world work before any draw could be classified

		FirstPerson,
		Reflections,  // BSCubeMapCamera cubemaps; (batch 39) the draws no row below claims, and clears
		// (batch 39, item 1) The water reflection cubemap split per draw.
		ReflLODLand,
		ReflLODObjects,
		ReflLODTrees,
		ReflSky,
		Imagespace,   // the engine's post-processing chain (and imagespace draws inside the world)
		UI,

		// Community Shaders' own work
		CsPasses,     // everything inside a GpuPassTimers interval (the GPU Passes table)
		CsOther,      // our untimed work: prepasses, deferred composite
		CsUpscaling,  // DLSS / FSR / NIS and the copies around them
		CsOverlay,    // ImGui: this overlay and the CS menu

		// (47h) Diagnostic "Split Transparent Pass by Shader" (default off, not saved): the Transparent row's draws by shader /
		// Lighting technique, a timestamp at every change. At the end so the older values keep their numbers.
		TransparentLighting,
		TransparentHair,
		TransparentEye,
		TransparentEffect,
		TransparentOther,

		// (perf-matsplit) The opaque pass split by material, read off each draw's shader descriptor
		// (technique + flags). OpaqueTerrain / OpaqueObjects above keep their numbers and become
		// "Terrain" (not PBR) and "Objects: standard". At the end so the older values keep theirs.
		OpaqueTerrainPbr,          // MTLand / MTLandLODBlend with the TruePBR flag
		OpaqueObjectsPbr,          // TruePBR objects, any technique
		OpaqueObjectsParallax,     // technique Parallax (height map)
		OpaqueObjectsParallaxOcc,  // technique ParallaxOcc
		OpaqueObjectsMultiLayer,   // technique MultilayerParallax
		OpaqueObjectsEnvmap,       // technique Envmap (cube map reflections; complex material)
		OpaqueObjectsGlow,         // technique Glowmap
		OpaqueObjectsSnowSparkle,  // technique MultiIndexSparkle (snow with sparkles)
		OpaqueObjectsProjected,    // ProjectedUV flag (directional snow / moss cover), plain technique

		// The scene walk that finds the casters of a light's shadow maps (CPU only, before ShadowLocalLights draws them), and LightShadowCache's
		// two parts: comparing the kept maps with the scene; copying, clearing, joining and checking them.
		ShadowCollect,
		ShadowCheck,
		ShadowCopy,

		Count
	};

	/// (perf-matsplit) The rows of the opaque pass, in display order, with their stable machine
	/// names (F12 JSON key, and the F7 trace columns opq_<short>_gpu_ms / opq_<short>_draws).
	struct OpaquePhaseRow
	{
		GpuPhase phase;
		const char* key;    ///< F12 JSON engine_passes key
		const char* shortName;  ///< F7 trace column stem
	};
	inline constexpr OpaquePhaseRow kOpaquePhaseRows[] = {
		{ GpuPhase::OpaqueTerrain, "opaque_terrain_standard", "terrain_standard" },
		{ GpuPhase::OpaqueTerrainPbr, "opaque_terrain_pbr", "terrain_pbr" },
		{ GpuPhase::OpaqueObjects, "opaque_objects_standard", "obj_standard" },
		{ GpuPhase::OpaqueObjectsPbr, "opaque_objects_pbr", "obj_pbr" },
		{ GpuPhase::OpaqueObjectsParallax, "opaque_objects_parallax", "obj_parallax" },
		{ GpuPhase::OpaqueObjectsParallaxOcc, "opaque_objects_parallax_occlusion", "obj_parallax_occ" },
		{ GpuPhase::OpaqueObjectsMultiLayer, "opaque_objects_multilayer", "obj_multilayer" },
		{ GpuPhase::OpaqueObjectsEnvmap, "opaque_objects_envmap", "obj_envmap" },
		{ GpuPhase::OpaqueObjectsGlow, "opaque_objects_glow", "obj_glow" },
		{ GpuPhase::OpaqueObjectsSnowSparkle, "opaque_objects_snow_sparkle", "obj_snow_sparkle" },
		{ GpuPhase::OpaqueObjectsProjected, "opaque_objects_projected", "obj_projected" },
		{ GpuPhase::OpaqueCharacters, "opaque_characters", "characters" },
		{ GpuPhase::OpaqueTrees, "opaque_trees", "trees" },
		{ GpuPhase::OpaqueGrass, "opaque_grass", "grass" },
		{ GpuPhase::OpaqueDistant, "opaque_distant", "distant" },
		{ GpuPhase::OpaqueOther, "opaque_other", "other" },
	};

	/// True for every row of the opaque pass (the rows that get pixel counts).
	constexpr bool IsOpaquePhase(GpuPhase a_phase)
	{
		for (const auto& row : kOpaquePhaseRows)
			if (row.phase == a_phase)
				return true;
		return false;
	}

	/// @brief What a hook pushes. A scope either maps to one phase or splits per draw.
	enum class GpuScope : uint8_t
	{
		ShadowMaps,
		ShadowSun,    // splits per shadow map (target + slice of each draw)
		ShadowSlice,  // (batch 37a) one engine RenderShadowmap call; pushed with an explicit phase
		ShadowLocal,
		ShadowCollect,  // a light's scene walk (vfunc 0x09)
		ShadowCheck,    // LightShadowCache, inside ShadowCollect
		ShadowCopy,     // LightShadowCache, inside ShadowLocal
		ShadowMask,
		WaterPrep,
		DepthPrepass,  // (batch 39) splits per draw into the Depth* rows
		World,         // splits into sky / water / transparent / imagespace
		Opaque,        // splits into terrain / objects / characters / trees / grass / LOD
		FirstPerson,
		Reflections,  // (batch 39) splits per draw into the Refl* rows
		Imagespace,
		UI,
		CsPasses,
		CsOther,
		CsUpscaling,
		CsOverlay,
		Count
	};

	/**
	 * @brief One chain of GPU timestamps per frame, one timestamp per stage switch.
	 *
	 * The frame is opened right after Present returns and closed right before the next
	 * Present. In between, hooks push and pop scopes, and inside the scopes that split per
	 * draw (shadow cascades, the opaque pass, the rest of the world) State::Draw reclassifies
	 * every draw. A timestamp is issued only when the resulting stage actually changes, so a
	 * frame costs tens to a few hundred queries, never one per draw.
	 *
	 * The interval between two consecutive timestamps belongs to the stage that was active
	 * after the first of them. That makes every row EXCLUSIVE - a scope nested inside
	 * another (one of our passes inside the opaque pass, a shadow light inside the shadow
	 * pass) takes its time away from the outer one - and the rows add up to the whole chain
	 * by construction, so nothing is counted twice.
	 *
	 * Query rules, same as GpuFrameTimer: D3D11 forbids nesting disjoint queries, and
	 * GpuPassTimers holds one open around each of our passes. Only the first and the last
	 * timestamp get a (degenerate) disjoint window of their own, both at Present where no
	 * pass interval is open; a frame is valid if both report the same non-zero frequency and
	 * no Disjoint flag. The timestamps in between are plain End() calls, which D3D11 allows
	 * anywhere. Results are read back with DONOTFLUSH out of a small ring, never waited for.
	 *
	 * Everything is a no-op unless the overlay's detail tables are on screen, an F7 trace records or an F12 save is being
	 * measured (Util::DetailTiming). Render thread only.
	 */
	class GpuPhaseTimeline
	{
	public:
		static GpuPhaseTimeline* GetSingleton();

		/// @brief Installs the engine hooks this timeline needs that nobody else owns.
		static void InstallHooks();

		/// @brief Opens a frame. Call right after the real Present returns.
		void BeginFrame();
		/// @brief Closes the frame. Call right before the real Present.
		void EndFrame();

		void Push(GpuScope a_scope);
		/// @brief (batch 37a) Pushes a scope that bills to a_phase instead of the scope's default.
		void PushPhase(GpuScope a_scope, GpuPhase a_phase);
		/// @brief Pops a_scope and anything still above it. Ignored if it is not on the stack.
		void Pop(GpuScope a_scope);

		/// @brief True while a frame is being recorded (see Util::DetailTiming).
		bool IsRecording() const { return frameActive; }
		/// @brief (perf-matsplit) True if the frame that just ended (EndFrame, before Present) was recorded:
		/// what the F7 trace row, closed after Present, asks.
		bool RecordedLastFrame() const { return lastFrameRecorded; }

		/// @brief (batch 37a) What the directional light reported this frame, for the shadow diagnostics.
		struct ShadowInfo
		{
			bool valid = false;
			bool sliceHooks = false;        ///< the per-shadow-map call-site hooks are installed (SE 1.5.97)
			uint32_t sunCascades = 0;       ///< BSShadowLight::shadowMapCount of the directional light
			bool drawFocusShadows = false;  ///< BSShadowDirectionalLight +0x558
			uint32_t focusShadows = 0;      ///< focus maps rendered this frame
			uint32_t localShadowMaps = 0;   ///< spot/omni RenderShadowmaps calls this frame
			bool godRayPass = false;        ///< god-ray maps were rendered this frame
			float startSplit[3]{};
			float endSplit[3]{};
			float unitsPerTexel[3]{};
			int32_t port[3][4]{};  ///< left, right, top, bottom of each cascade's viewport
		};

		/// @brief (batch 37a) Called by the shadow hooks. Not part of the public interface otherwise.
		void NoteDirectionalLight(void* a_light);
		void NoteLocalShadowMap()
		{
			if (frameActive)
				++frameShadow.localShadowMaps;
		}
		void NoteFocusShadowMap()
		{
			if (frameActive)
				++frameShadow.focusShadows;
		}
		void NoteGodRayPass()
		{
			if (frameActive)
				frameShadow.godRayPass = true;
		}
		void SetSliceHooksInstalled(bool a_installed) { sliceHooksInstalled = a_installed; }

		/// @brief Per-draw hook (State::Draw). Reclassifies the draw in split scopes and counts it.
		void OnDraw(RE::BSShader* a_shader, uint32_t a_vertexDescriptor, uint32_t a_pixelDescriptor)
		{
			if (lightWork && a_shader)
				++lightWork->draws;
			if (frameActive)
				OnDrawActive(a_shader, a_vertexDescriptor, a_pixelDescriptor);
		}

		/// RE::BSShader::Type::Total (checked in the .cpp).
		static constexpr size_t kShaderTypeCount = 11;
		/// (perf-matsplit) Pixel counts are taken on one recorded frame in this many.
		static constexpr uint32_t kStatsEveryNthFrame = 16;
		/// (review M-1) Frames after a pixel-count frame whose frame time can still carry its cost.
		static constexpr uint32_t kPixelLagFrames = 2;
		static constexpr const char* kPixelCountsOffStatus = "off: switched off (Count Pixels per Material Row)";

		/// @brief (review M-1) Pixel counts per opaque row are opt-in (Performance Overlay checkbox, not saved).
		void SetPixelCounts(bool a_on);
		bool PixelCountsOn() const { return pixelCountsOn; }
		/// @brief (review M-1) 0 = this frame's time is clean; 1 = this frame issues the pixel-count queries; 2 = one of the
		/// kPixelLagFrames frames after one. "This frame" = the one being recorded (Present to Present: the overlay's frame
		/// clock), or, at the F7 row (after EndFrame, before the next BeginFrame), the one that just ended.
		uint8_t PixelCountFrameMark() const { return pixelMark; }

		struct Report
		{
			bool hasSample = false;
			std::array<float, static_cast<size_t>(GpuPhase::Count)> ms{};
			std::array<float, static_cast<size_t>(GpuPhase::Count)> draws{};
			float totalMs = 0.0f;             ///< first to last timestamp of the frame
			float timestampsPerFrame = 0.0f;  ///< smoothed, for the tooltip
			uint32_t droppedFrames = 0;       ///< frames that hit the timestamp cap
			/// Draws that landed in Untracked, by RE::BSShader::Type: what to hook next if that row is big.
			std::array<float, kShaderTypeCount> untrackedDrawsByType{};
			std::array<uint32_t, kShaderTypeCount> lastUntrackedDrawsByType{};  // (54h) the last recorded frame, for the F7 trace

			// (batch 37a) Render-thread CPU wall time while each stage was active (QPC at every
			// stage switch), smoothed like the GPU times, plus the unsmoothed last frame of all three.
			bool hasCpuSample = false;
			std::array<float, static_cast<size_t>(GpuPhase::Count)> cpuMs{};
			std::array<float, static_cast<size_t>(GpuPhase::Count)> lastMs{};
			std::array<float, static_cast<size_t>(GpuPhase::Count)> lastDraws{};
			std::array<float, static_cast<size_t>(GpuPhase::Count)> lastCpuMs{};
			ShadowInfo shadow;  ///< last recorded frame
			/// (46a) steady_clock tick (time_since_epoch().count()) of the last GPU sample taken in; 0 = none.
			int64_t sampleTick = 0;

			// (perf-matsplit) Pixels shaded per frame (pipeline-statistics PSInvocations) per opaque row,
			// from one frame in kStatsEveryNthFrame (those frames' times are left out of ms); valid if hasPixelSample.
			std::array<float, static_cast<size_t>(GpuPhase::Count)> psInvocations{};
			std::array<float, static_cast<size_t>(GpuPhase::Count)> lastPsInvocations{};
			bool hasPixelSample = false;
			/// Engine draws issued inside one of our timed passes nested in the opaque pass (Terrain
			/// Blending replays the landscape and the objects blended into it there), billed to the
			/// opaque rows instead of "Timed passes". Smoothed per frame.
			float replayedOpaqueDraws = 0.0f;
			float lastReplayedOpaqueDraws = 0.0f;
			/// "Running" / "off" line of the material split and of the pixel counts, with the reason.
			std::string splitStatus = "off: the engine pass table has not been shown yet";
			std::string pixelStatus = kPixelCountsOffStatus;
		};

		const Report& Get() const { return report; }

		/// @brief A light's shadow maps, always measured: two clock reads around each of the two engine calls per light. The time (and, while
		/// drawing, the draws) go to the light's entry of this frame; the frame joins the window at BeginFrame, and a window ends as one line
		/// in the log.
		struct LightWorkScope
		{
			LightWorkScope(RE::BSShadowLight* a_light, bool a_spot, bool a_collect);
			~LightWorkScope();
			LightWorkScope(const LightWorkScope&) = delete;
			LightWorkScope& operator=(const LightWorkScope&) = delete;

		private:
			LightShadowWindow::LightWork* work;
			int64_t start;
			bool collect;
		};
		/// The window being filled, how long it has run, and whether the collection is measured (SE 1.5.97).
		const LightShadowWindow::Window& LightWindow() const { return lightWindow; }
		double LightWindowSeconds() const;
		/// LightShadowCache, inside the light's collect scope: what the check took, and whether the light's kept map is used this frame.
		void NoteLightCheck(float a_ms, bool a_kept);
		bool LightCollectMeasured() const { return lightCollectHooks; }

		void Reset();

	private:
		static constexpr int kFramesInFlight = 5;
		// Per-frame cap. Normal frames need tens to a few hundred; a frame that runs out is
		// dropped (its attribution after the cap would be wrong) and counted in the report.
		// (batch 39) 4096: the depth prepass and the reflection cubemap now switch rows per draw too.
		// (perf-matsplit) 8192: the opaque pass switches per material, and the draws Terrain Blending
		// replays are split too. The bound is one stamp per draw in the split scopes (depth prepass +
		// opaque + reflections, ~3500 in a busy exterior); queries are still created on first use only.
		static constexpr int kMaxTimestamps = 8192;
		// (perf-matsplit) Pixel counts: one pipeline-statistics query per opaque row switch, on one
		// frame in kStatsEveryNthFrame only (their Begin/End may cost the GPU a little, so that frame's
		// times are not used). Cap per frame = one per opaque draw.
		static constexpr int kMaxStats = 4096;
		// (54h) Created ahead while the timeline is off, so F7 / F12 do not create hundreds on the first recorded frame. A busy
		// exterior uses about 300 per frame; more are still created on first use.
		static constexpr int kPrewarmTimestamps = 768;
		static constexpr int kPrewarmPerFrame = 16;
		static constexpr int kMaxDepth = 16;
		static constexpr double kMinPlausibleMs = 0.05;
		static constexpr double kMaxPlausibleMs = 2000.0;

		struct FrameSlot
		{
			winrt::com_ptr<ID3D11Query> disjointBegin;
			winrt::com_ptr<ID3D11Query> disjointEnd;
			std::vector<winrt::com_ptr<ID3D11Query>> stamps;
			std::vector<GpuPhase> phases;  // phases[i] owns the interval stamps[i] -> stamps[i + 1]
			int count = 0;
			bool pending = false;
			bool truncated = false;
			// (perf-matsplit) Pixel-count frame: statsPool[i] (pipeline statistics) covers the stretch billed to statsPhases[i].
			int statsCount = 0;
			bool statsFrame = false;
			bool statsOpen = false;     // stats[statsCount - 1] is between Begin and End
			bool statsTruncated = false;
		};

		struct StackEntry
		{
			GpuScope scope;
			GpuPhase phase;
		};

		enum class SlotStatus
		{
			NotReady,
			Ready,
			Invalid
		};

		bool OverlayWantsTimings() const;
		void Prewarm(int a_queries);
		bool EnsureStamp(FrameSlot& a_slot, int a_index) const;
		bool EnsureDisjoint(FrameSlot& a_slot) const;
		bool EnsureStats(int a_index);
		void AdvancePixelMark(bool a_statsFrame);
		void SwitchStats(FrameSlot& a_slot, GpuPhase a_phase);
		void SwitchTo(GpuPhase a_phase);
		void OnDrawActive(RE::BSShader* a_shader, uint32_t a_vertexDescriptor, uint32_t a_pixelDescriptor);
		GpuPhase ClassifyDirectionalShadowDraw() const;
		void RollLightWindow();
		void Collect();
		SlotStatus TryRead(FrameSlot& a_slot, std::array<double, static_cast<size_t>(GpuPhase::Count)>& a_outMs, double& a_outTotalMs);
		SlotStatus TryReadStats(FrameSlot& a_slot, std::array<double, static_cast<size_t>(GpuPhase::Count)>& a_outPixels);
		void SetSplitStatus(std::string a_status);
		void SetPixelStatus(std::string a_status);

		FrameSlot slots[kFramesInFlight];
		int writeSlot = 0;
		bool frameActive = false;
		bool wasOff = true;       // (54h) nothing was recorded on the previous frame
		DetailTiming::Average gpuAverage;    // GPU times, restarted when the timeline comes back on
		DetailTiming::Average frameAverage;  // draw counts and CPU times (known at once, so ahead of the GPU times)
		ID3D11Device* queryDevice = nullptr;

		StackEntry stack[kMaxDepth]{};
		int depth = 0;
		int overflowDepth = 0;  // pushes beyond kMaxDepth, popped without effect
		GpuPhase current = GpuPhase::Untracked;

		std::array<uint32_t, static_cast<size_t>(GpuPhase::Count)> frameDraws{};
		std::array<int64_t, static_cast<size_t>(GpuPhase::Count)> frameCpuTicks{};
		int64_t lastSwitchTicks = 0;
		ShadowInfo frameShadow;
		bool sliceHooksInstalled = false;
		// The light shadow maps' own measurement (LightWorkScope).
		bool lightCollectHooks = false;
		std::array<LightShadowWindow::LightWork, 8> frameLights{};
		size_t frameLightCount = 0;
		LightShadowWindow::LightWork* lightWork = nullptr;     // the light whose maps are being drawn: its draws are counted
		LightShadowWindow::LightWork* lightWalked = nullptr;  // the light whose scene walk runs
		LightShadowWindow::Window lightWindow;
		int64_t lightWindowStart = 0;            // 0: no frame yet
		const void* lightWindowPlace = nullptr;  // interior cell or worldspace
		std::string lightWindowScene;
		std::array<uint32_t, kShaderTypeCount> frameUntrackedTypes{};
		std::vector<UINT64> scratchTicks;
		// (perf-matsplit)
		uint32_t recordedFrames = 0;  // frames opened since the table was shown (picks the pixel-count frames)
		bool lastFrameRecorded = false;
		uint32_t frameReplayedOpaqueDraws = 0;
		bool reseedPixels = true;
		HRESULT statsCreateError = S_OK;  // first CreateQuery(PIPELINE_STATISTICS) failure; pixel counts then stay off
		// One pool for all slots (review note): a pixel-count frame is dropped or read within kFramesInFlight frames, and
		// the next one is kStatsEveryNthFrame frames later.
		static_assert(static_cast<int>(kStatsEveryNthFrame) > kFramesInFlight);
		std::vector<winrt::com_ptr<ID3D11Query>> statsPool;
		std::vector<GpuPhase> statsPhases;
		bool pixelCountsOn = false;
		uint32_t framesSinceStats = kPixelLagFrames + 1;
		uint8_t pixelMark = 0;
		Report report;
	};

	/// @brief RAII push/pop of a GpuPhaseTimeline scope.
	struct GpuPhaseScope
	{
		explicit GpuPhaseScope(GpuScope a_scope) :
			scope(a_scope)
		{
			GpuPhaseTimeline::GetSingleton()->Push(scope);
		}
		~GpuPhaseScope() { GpuPhaseTimeline::GetSingleton()->Pop(scope); }

		GpuPhaseScope(const GpuPhaseScope&) = delete;
		GpuPhaseScope& operator=(const GpuPhaseScope&) = delete;

	private:
		GpuScope scope;
	};
}
