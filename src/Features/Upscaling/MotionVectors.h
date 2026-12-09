#pragma once

/**
 * (54a) Motion-vector track M1 (specs/brief-54a.md, reviews/audit-motion-vectors-2026-12.md).
 *
 * - The vertex-stage switch for wind-swayed foliage (Lighting.hlsl TREE_ANIM, VS b3 "MotionVectorSwitches"): bound with the
 *   engine's per-frame state (Deferred::Renderer_ResetState) and again at StartDeferred.
 * - Upscaling > Advanced > Diagnostics: the "Motion Vectors (Game)" debug view (kMOTION_VECTOR of this frame, after every
 *   opaque and forward draw, drawn into kMAIN after upscaling and before post-processing), the idle-object "first move"
 *   check (main G-buffer pass, RT not needed), the motion-vector texture format (log once, F7 header).
 */
namespace MotionVectors
{
	/// Per-frame counts of the first-move check (the last finished frame).
	struct FrameStats
	{
		uint32_t firstMoves = 0;       ///< geometry whose world transform changed after >= kStillFrames unchanged drawn frames
		uint32_t stalePrevious = 0;    ///< of those: the engine's previousWorld is not the world we recorded last frame
		uint32_t idleStale = 0;        ///< still geometry (>= kStillFrames) drawn with previousWorld != world (a constant false vector)
		uint32_t treeAnimDraws = 0;    ///< Lighting TREE_ANIM draws in the G-buffer pass (they read the tree-sway switch)
		uint32_t tracked = 0;          ///< geometry records alive
		float checkUs = -1.0f;         ///< CPU time of the check (render thread), -1 = check off
	};

	inline constexpr uint32_t kStillFrames = 30;

	/** @brief Binds (and when the switch changed, updates) the 16-byte VS b3 constants. Render thread. */
	void BindVertexConstants(ID3D11DeviceContext* a_context);

	/** @brief One Lighting SetupGeometry in the main G-buffer pass (Hooks.cpp; deferredPass only). */
	void OnLightingGeometry(uint32_t a_rawTechnique, const RE::BSGeometry* a_geometry);

	/**
	 * @brief Every frame in Main_PostProcessing after upscaling, before the post chain: closes the frame's counts, logs the
	 * motion-vector format once, draws the debug view when it is on.
	 * @param a_renderSize the frame's render size, taken inside the dynamic-resolution window (before PerformUpscaling).
	 */
	void OnBeforePostProcessing(float2 a_renderSize);

	void ClearShaderCache();

	/** @brief The two A/B switches (Upscaling > Advanced > Motion Vectors (A/B)), alphabetical. */
	void DrawSwitches();
	/** @brief The diagnostics entries (Upscaling > Advanced > Diagnostics), alphabetical. */
	void DrawDiagnostics();

	FrameStats LastFrame();
	/** @brief One header line for F7 (format, switches, check). */
	std::string DescribeForTrace();
}
