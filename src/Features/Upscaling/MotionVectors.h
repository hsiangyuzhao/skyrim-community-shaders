#pragma once

#include "Features/Upscaling/RenderSpace.h"

#include <optional>

/**
 * (54a) Motion-vector track M1 (specs/brief-54a.md, reviews/audit-motion-vectors-2026-12.md, specs/spec-batch54a.md).
 *
 * - The vertex-stage switch for wind-swayed foliage (Lighting.hlsl TREE_ANIM, VS b3 "MotionVectorSwitches"): bound with the
 *   engine's per-frame state (Deferred::Renderer_ResetState) and again at StartDeferred. 1 = take the previous sway from
 *   WindTimers.y; 0 (also nothing bound) = the old math. 1 only while the setting is on AND this session's check of the engine's
 *   WindTimers.y (G-buffer TreeAnim draws, compared with last frame's .x of the same leaf node) confirms the data.
 * - Upscaling > Advanced > Diagnostics: the "Motion Vectors (Game)" debug view, the idle-object "first move" check (opt-in),
 *   the motion-vector texture format (log once, F7 header).
 */
namespace MotionVectors
{
	/// Per-frame counts (the last finished frame).
	struct FrameStats
	{
		uint32_t firstMoves = 0;     ///< geometry whose world transform changed after >= kStillFrames unchanged drawn frames
		uint32_t stalePrevious = 0;  ///< of those: the engine's previousWorld is not the world we recorded last frame
		uint32_t idleStale = 0;      ///< still geometry (>= kStillFrames) drawn with previousWorld != world
		uint32_t treeAnimDraws = 0;  ///< Lighting TREE_ANIM draws in the G-buffer pass
		uint32_t tracked = 0;        ///< first-move records alive
		float checkUs = -1.0f;       ///< CPU time of the first-move check incl. pruning (render thread), -1 = check off
		// WindTimers.y check (sampled TreeAnim draws of this frame whose leaf node was also sampled last frame).
		uint32_t windMatch = 0;     ///< y == last frame's x (and 0 <= x - y <= the step limit), or no advance (x == y == last x)
		uint32_t windConsumed = 0;  ///< y == this frame's x although the timer advanced: an earlier Lighting draw of the node this frame took it
		uint32_t windMismatch = 0;  ///< anything else
		bool windConfirmed = false;  ///< the new tree-sway path may run (as of this frame)
		uint8_t vsB3 = 0;            ///< at the first TreeAnim draw of the frame: 0 not checked, 1 ours, 2 foreign, 3 none
	};

	inline constexpr uint32_t kStillFrames = 30;

	/** @brief Binds (and when the effective switch changed, updates) the 16-byte VS b3 constants. Render thread. */
	void BindVertexConstants(ID3D11DeviceContext* a_context);

	/** @brief One Lighting SetupGeometry in the main G-buffer pass, right after the engine's (Hooks.cpp; deferredPass only). */
	void OnLightingGeometry(uint32_t a_rawTechnique, RE::BSGeometry* a_geometry);

	/**
	 * @brief Every frame in Main_PostProcessing after upscaling, before the post chain: closes the frame's counts, logs the
	 * motion-vector format once, draws the debug view when it is on.
	 * @param a_renderSize the frame's render size, taken inside the dynamic-resolution window (before PerformUpscaling).
	 */
	void OnBeforePostProcessing(float2 a_renderSize);

	/**
	 * @brief (54p) The frame's render space: RenderSpace::Compute of the screen size, the render size handed to OnBeforePostProcessing
	 * (before PerformUpscaling) and the kMOTION_VECTOR texture. The one source of the "Motion Vectors (Game)" debug view and Motion Blur;
	 * empty before the first frame.
	 */
	std::optional<RenderSpace::Space> FrameRenderSpace();

	void ClearShaderCache();

	/** @brief The two A/B switches (Upscaling > Advanced > Motion Vectors (A/B)), alphabetical. */
	void DrawSwitches();
	/** @brief The diagnostics entries (Upscaling > Advanced > Diagnostics), alphabetical. */
	void DrawDiagnostics();

	FrameStats LastFrame();
	/** @brief One header line for F7 (format, switches, the WindTimers.y check, the first-move check, the view). */
	std::string DescribeForTrace();
}
