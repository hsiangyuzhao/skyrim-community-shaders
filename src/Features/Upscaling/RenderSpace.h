#pragma once

/**
 * (54p) The render space of the frame: where the pre-upscale screen data lives once the upscaler has run.
 *
 * With DLSS / FSR at a render scale below 1, Skyrim renders into the top-left render rectangle of full-size (output-size) targets.
 * The motion vectors (kMOTION_VECTOR) and the pre-upscale depth (kMAIN_COPY depth, kPOST_ZPREPASS_COPY) keep that layout after
 * upscaling: the texture is output-sized, only the render rectangle holds data. Every consumer that reads them by screen position
 * must map the output position into that rectangle (reviews\motion-blur-dlss-54o-2026-12-20.md section 0).
 *
 * One computation for every reader: the "Motion Vectors (Game)" debug view (MotionVectors.cpp) and Motion Blur. The render size is
 * the frame's own, taken inside the dynamic-resolution window before PerformUpscaling (Upscaling::Main_PostProcessing,
 * Util::ConvertToDynamic(screenSize) = screenSize x upscaling.resolutionScale), rounded as Streamline's lowResExtent is
 * (std::lround(screenSize x resolutionScale), Upscaling.cpp), and never larger than the texture.
 *
 * Header-only, no game or D3D types: tools\motionblur_space_test.cpp checks it at render scales 1 / 0.667 / 0.5.
 */

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace RenderSpace
{
	struct Space
	{
		uint32_t outputWidth = 1, outputHeight = 1;    ///< the colour buffer after upscaling (screen)
		uint32_t renderWidth = 1, renderHeight = 1;    ///< the valid top-left rectangle of the render-space textures
		uint32_t textureWidth = 1, textureHeight = 1;  ///< the render-space textures themselves (kMOTION_VECTOR)

		/// The data covers only part of the output: an upscaler ran at a render scale below 1.
		bool Scaled() const { return renderWidth != outputWidth || renderHeight != outputHeight; }
		bool operator==(const Space&) const = default;
	};

	/**
	 * @brief The frame's render space.
	 * @param a_outputWidth / a_outputHeight the output (screen) size
	 * @param a_renderWidth / a_renderHeight the render size taken before PerformUpscaling (screen x resolution scale, unrounded)
	 * @param a_textureWidth / a_textureHeight the render-space texture (kMOTION_VECTOR); 0 = unknown (then the output size)
	 */
	inline Space Compute(float a_outputWidth, float a_outputHeight, float a_renderWidth, float a_renderHeight, uint32_t a_textureWidth, uint32_t a_textureHeight)
	{
		const auto whole = [](float a_value) { return static_cast<uint32_t>(std::max(1L, std::lround(std::max(a_value, 0.0f)))); };
		Space s;
		s.outputWidth = whole(a_outputWidth);
		s.outputHeight = whole(a_outputHeight);
		s.textureWidth = a_textureWidth ? a_textureWidth : s.outputWidth;
		s.textureHeight = a_textureHeight ? a_textureHeight : s.outputHeight;
		s.renderWidth = std::min(whole(a_renderWidth), s.textureWidth);
		s.renderHeight = std::min(whole(a_renderHeight), s.textureHeight);
		return s;
	}

	/// Must match motionblur_renderspace.hlsli (cbuffer MotionBlurRenderSpaceCB).
	struct alignas(16) ShaderConstants
	{
		float OutputSize[2];      ///< output pixels
		float RenderSize[2];      ///< render texels: the valid rectangle
		float RenderUVScale[2];   ///< RenderSize / texture size: screen UV -> texture UV of the render-space textures
		float OutputToRender[2];  ///< RenderSize / OutputSize: output pixels -> render texels
	};
	static_assert(sizeof(ShaderConstants) == 32);

	inline ShaderConstants MakeShaderConstants(const Space& a_space)
	{
		ShaderConstants c{};
		c.OutputSize[0] = static_cast<float>(a_space.outputWidth);
		c.OutputSize[1] = static_cast<float>(a_space.outputHeight);
		c.RenderSize[0] = static_cast<float>(a_space.renderWidth);
		c.RenderSize[1] = static_cast<float>(a_space.renderHeight);
		c.RenderUVScale[0] = c.RenderSize[0] / static_cast<float>(a_space.textureWidth);
		c.RenderUVScale[1] = c.RenderSize[1] / static_cast<float>(a_space.textureHeight);
		c.OutputToRender[0] = c.RenderSize[0] / c.OutputSize[0];
		c.OutputToRender[1] = c.RenderSize[1] / c.OutputSize[1];
		return c;
	}

	// ---- CPU mirror of the HLSL helper (motionblur_renderspace.hlsli), for tools\motionblur_space_test.cpp -------------------

	/// Screen UV -> UV in the render-space texture, clamped half a render texel inside the valid rectangle (no bilinear or point tap
	/// can reach the empty part of the texture). MBRenderUV.
	inline void ScreenUVToRenderUV(const ShaderConstants& c, const float a_uv[2], float a_out[2])
	{
		for (int i = 0; i < 2; ++i) {
			const float half = 0.5f / c.RenderSize[i];
			a_out[i] = std::clamp(a_uv[i], half, 1.0f - half) * c.RenderUVScale[i];
		}
	}

	/// Output pixel -> the render texel under its centre. MBRenderTexelOfOutputPixel.
	inline void OutputPixelToRenderTexel(const ShaderConstants& c, const uint32_t a_pixel[2], uint32_t a_out[2])
	{
		for (int i = 0; i < 2; ++i) {
			const uint32_t t = static_cast<uint32_t>((static_cast<float>(a_pixel[i]) + 0.5f) * c.OutputToRender[i]);
			a_out[i] = std::min(t, static_cast<uint32_t>(c.RenderSize[i]) - 1u);
		}
	}

	/// Output pixel range [o0, o1) -> the render texels [r0, r1) under it (at least one). MBRenderTexelsOfOutputRange.
	inline void OutputRangeToRenderTexels(const ShaderConstants& c, const float a_o0[2], const float a_o1[2], uint32_t a_r0[2], uint32_t a_r1[2])
	{
		for (int i = 0; i < 2; ++i) {
			const uint32_t n = static_cast<uint32_t>(c.RenderSize[i]);
			a_r0[i] = std::min(static_cast<uint32_t>(std::floor(a_o0[i] * c.OutputToRender[i])), n - 1u);
			a_r1[i] = std::clamp(static_cast<uint32_t>(std::ceil(a_o1[i] * c.OutputToRender[i])), a_r0[i] + 1u, n);
		}
	}
}
