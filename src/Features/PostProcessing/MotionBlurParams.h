#pragma once

/**
 * (54p) Motion Blur's strength (V2, contract M1/M3 in docs\roadmap.md, user 2026-12-20).
 *
 * - The user sets one exposure time in milliseconds (no presets). The streak of a moving point is its on-screen speed x the exposure time:
 *   per rendered frame, its per-frame motion x ExposureFraction = exposure / the frame's real time (at most 1: the exposure cannot be longer
 *   than the frame it belongs to). The same turn gives the same streak at 40, 60 or 120 fps.
 * - The frame time is the engine's real time between rendered frames (UpscalingCamera::WorldCamera::realFrameSeconds; frame generation's
 *   inserted frames are not rendered frames and do not count).
 * - The reconstruction gathers on both sides of a pixel, so the reach on each side is half the streak (ReachPerFrameMotion).
 * - One length limit: the whole streak is at most kMaxStreakWidthFraction of the output width (Unreal's Max is 5 %); the reach limit
 *   MaxRadiusPx is half of it, and the tile is that radius (McGuire et al. 2012). Resolution-independent: no pixel clamp.
 *
 * Header-only, no game types: tools\motionblur_space_test and tools\motionblur_gpu_test check these with the real shaders.
 */

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace MotionBlurParams
{
	/// Exposure time, milliseconds: the default (about the old shortest setting, 1/8 of a frame, at 60 fps) and the menu range.
	inline constexpr float kDefaultExposureMs = 2.0f;
	inline constexpr float kMinExposureMs = 0.0f;
	inline constexpr float kMaxExposureMs = 33.0f;
	/// Floor of the frame time in the division (a tiny or zero frame time must not divide by zero; the fraction is capped at 1 anyway).
	inline constexpr float kMinFrameSeconds = 1.0e-4f;
	/// Longest whole streak, as a fraction of the output width.
	inline constexpr float kMaxStreakWidthFraction = 0.03f;

	/// The frame time is usable: positive and finite (the engine reports 0 before its first timed frame).
	inline bool FrameTimeKnown(float a_frameSeconds)
	{
		return std::isfinite(a_frameSeconds) && a_frameSeconds > 0.0f;
	}

	/// Whole streak as a fraction of the per-frame motion: exposure / real frame time, clamped to [0, 1] (M3). 0 when the frame time is unknown.
	inline float ExposureFraction(float a_exposureMs, float a_frameSeconds)
	{
		if (!FrameTimeKnown(a_frameSeconds) || !(a_exposureMs > 0.0f))
			return 0.0f;
		const float exposureSeconds = std::min(a_exposureMs, kMaxExposureMs) * 0.001f;
		return std::clamp(exposureSeconds / std::max(a_frameSeconds, kMinFrameSeconds), 0.0f, 1.0f);
	}

	/// Blur reach on each side of a pixel per unit of per-frame motion (the gather is mirrored): half the exposure fraction.
	inline float ReachPerFrameMotion(float a_exposureMs, float a_frameSeconds)
	{
		return 0.5f * ExposureFraction(a_exposureMs, a_frameSeconds);
	}

	/// Largest reach on each side, output pixels: half the longest streak.
	inline float MaxRadiusPx(uint32_t a_outputWidth)
	{
		return 0.5f * kMaxStreakWidthFraction * static_cast<float>(a_outputWidth);
	}

	/// Tile edge, output pixels: the largest reach, rounded up (McGuire et al. 2012: tile = maximum radius).
	inline uint32_t TileSize(uint32_t a_outputWidth)
	{
		return std::max(4u, static_cast<uint32_t>(std::ceil(MaxRadiusPx(a_outputWidth))));
	}
	/// (54o) The rework passes' constants, cbuffer MotionBlurV2CB (b0) of motionblur_v2common.hlsli. (54p) Plain types, so the GPU test fills the
	/// plugin's own layout; no sizes here: sizes and addresses are the render-space constants (b1, RenderSpace::ShaderConstants).
	struct alignas(16) V2Constants
	{
		float InvViewProj[16];
		float ViewProjUnjittered[16];
		float PrevViewProjUnjittered[16];
		float CameraDelta[4];  ///< xyz: this frame's camera position minus last frame's (PosAdjust - PreviousPosAdjust)
		float PlayerDelta[4];  ///< (V2 M2) xyz: this frame's player position minus last frame's (UpscalingCamera::WorldCamera, same frames)
		float Strengths[4];
		float DepthParams[4];
		float ReachPerFrameMotion;  ///< (V2 M1) ReachPerFrameMotion(exposure, real frame time): half the exposure fraction
		float MaxRadiusPx;          ///< (54p) MaxRadiusPx(output width): half the longest streak
		uint32_t SampleCount;
		uint32_t TileSize;
		uint32_t TileCount[2];
		float SoftZ;
		uint32_t Flags;  ///< (54o rework 3) kFlagPreForward, kFlagFirstPerson (motionblur_v2common.hlsli)
	};
	static_assert(sizeof(V2Constants) == 18 * 16);
}
