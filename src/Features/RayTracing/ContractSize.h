#pragma once
// (54i) The size of the visibility contract's forward records (t54 / t58) at the prewarm, behind a loading screen. No engine or D3D type here:
// tools/contract_size_test.cpp runs it.
//
// The 54g fault: the prewarm asked ConvertToDynamic, which answers the OUTPUT size while the engine's dynamic-resolution lock is set (every
// loading screen), counted the records as ready because a texture existed, and the first visible frame with hair made them again at the render size.

#include <cstdint>

namespace RayTracingContractSize
{
	struct Size
	{
		std::uint32_t width = 0, height = 0;
		[[nodiscard]] constexpr bool Valid() const { return width != 0 && height != 0; }
		constexpr bool operator==(const Size&) const = default;
	};

	/// RunFrame's render size (truncated, as there): the screen times the upscaler's scale, which the loading lock does not change.
	[[nodiscard]] constexpr Size FromScale(float a_screenW, float a_screenH, float a_scaleX, float a_scaleY)
	{
		return { static_cast<std::uint32_t>(a_screenW * a_scaleX), static_cast<std::uint32_t>(a_screenH * a_scaleY) };
	}

	/// The size to prepare. The translation takes the hair layer's size, so an existing layer decides while it agrees with the render size
	/// (a texel of rounding); a layer left from another quality mode does not: the next traced frame makes it again at the render size.
	/// Not valid: the render size is not known yet (before the upscaler's first frame).
	[[nodiscard]] constexpr Size Wanted(Size a_hairLayer, Size a_render)
	{
		constexpr auto close = [](std::uint32_t a, std::uint32_t b) { return (a > b ? a - b : b - a) <= 1u; };
		if (!a_render.Valid())
			return {};
		return a_hairLayer.Valid() && close(a_hairLayer.width, a_render.width) && close(a_hairLayer.height, a_render.height) ? a_hairLayer : a_render;
	}

	/// The prewarm's "ready": records exist at exactly the wanted size.
	[[nodiscard]] constexpr bool Ready(bool a_exists, Size a_records, Size a_wanted)
	{
		return a_exists && a_wanted.Valid() && a_records == a_wanted;
	}
}
