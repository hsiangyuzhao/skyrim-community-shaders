#pragma once

/**
 * (54p) Motion Blur's strength, in shutter terms (contract specs\contracts\motion-blur-render-space.zh.md, user 2026-12-20).
 *
 * - Shutter: the fraction of the per-frame motion the exposure covers, i.e. the whole streak of a moving point. Presets Very Short 1/8,
 *   Short 3/16, Medium 1/4, Long 3/8, Very Long 1/2 of a frame (a film 180 degree shutter is 1/2).
 * - The reconstruction gathers on both sides of a pixel, so the reach on each side is half the streak: ReachPerMotion = Shutter / 2
 *   (the 54o code gave each side the full shutter: every preset was twice its label).
 * - One length limit: the whole streak is at most kMaxStreakWidthFraction of the output width (Unreal's Max is 5 %); the reach limit
 *   MaxRadiusPx is half of it, and the tile is that radius (McGuire et al. 2012). Resolution-independent: no pixel clamp.
 * Per rendered frame: no target frame rate (the user wants low-fps smoothing).
 *
 * Header-only, no game types: tools\motionblur_gpu_test checks the streak lengths with the real shaders.
 */

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace MotionBlurParams
{
	inline constexpr int kPresetCount = 5;
	/// Whole streak per preset, as a fraction of the per-frame motion: 1/8, 3/16, 1/4, 3/8, 1/2.
	inline constexpr float kShutter[kPresetCount] = { 0.125f, 0.1875f, 0.25f, 0.375f, 0.5f };
	/// Longest whole streak, as a fraction of the output width.
	inline constexpr float kMaxStreakWidthFraction = 0.03f;

	inline float Shutter(int a_preset)
	{
		return kShutter[std::clamp(a_preset, 0, kPresetCount - 1)];
	}

	/// Blur reach on each side of a pixel per unit of per-frame motion (the gather is mirrored).
	inline float ReachPerMotion(int a_preset)
	{
		return 0.5f * Shutter(a_preset);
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
		float CameraDelta[4];
		float Strengths[4];
		float DepthParams[4];
		float ReachPerMotion;  ///< (54p) ReachPerMotion(preset): shutter fraction / 2 (the gather is mirrored)
		float MaxRadiusPx;     ///< (54p) MaxRadiusPx(output width): half the longest streak
		uint32_t SampleCount;
		uint32_t TileSize;
		uint32_t TileCount[2];
		float SoftZ;
		uint32_t Flags;  ///< (54o rework 3) kFlagPreForward, kFlagFirstPerson (motionblur_v2common.hlsli)
	};
	static_assert(sizeof(V2Constants) == 17 * 16);
}
