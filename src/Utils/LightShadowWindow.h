#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>

/**
 * @brief What the game's light shadow maps cost over the last minute or so: medians and maxima per frame and per light, without keeping samples.
 *
 * Pure (no engine types): tools/light_shadow_window_test.cpp compiles this file. GpuPhaseTimeline feeds it at every Present and writes
 * Describe() to the log when a window ends (kSeconds, or another scene).
 */
namespace Util::LightShadowWindow
{
	inline constexpr double kSeconds = 60.0;

	/// Median by bins of a fixed width (the last bin takes everything above), exact maximum and count.
	class Series
	{
	public:
		static constexpr std::size_t kBins = 2048;

		explicit Series(float a_width) :
			width(a_width) {}

		void Add(float a_value)
		{
			if (!(a_value >= 0.0f))  // a clock that went back, or not a number
				a_value = 0.0f;
			const float bin = a_value / width;
			++bins[bin < static_cast<float>(kBins - 1) ? static_cast<std::size_t>(bin) : kBins - 1];
			max = std::max(max, a_value);
			++count;
		}
		/// The lower median: the middle of its bin, or the maximum if that is less (0: nothing added).
		[[nodiscard]] float Median() const
		{
			const std::uint32_t half = (count + 1) / 2;
			std::uint32_t seen = 0;
			for (std::size_t i = 0; count && i < kBins; ++i)
				if ((seen += bins[i]) >= half)
					return i == kBins - 1 ? max : std::min(max, (static_cast<float>(i) + 0.5f) * width);
			return 0.0f;
		}
		[[nodiscard]] float Max() const { return max; }
		[[nodiscard]] std::uint32_t Count() const { return count; }
		void Clear()
		{
			bins.fill(0);
			max = 0.0f;
			count = 0;
		}

	private:
		float width;
		float max = 0.0f;
		std::uint32_t count = 0;
		std::array<std::uint32_t, kBins> bins{};
	};

	/// The three measurements, of a frame or of one light in it.
	struct Cost
	{
		Series collectMs{ 0.01f };  ///< the scene walk that finds the casters (BSShadowLight vfunc 0x09), the check included
		Series checkMs{ 0.01f };    ///< comparing what is in the kept map with the scene (LightShadowCache)
		Series drawMs{ 0.01f };     ///< drawing them (vfunc 0x0A, character maps of a spot light and the self-check included)
		Series draws{ 16.0f };

		void Add(float a_collectMs, float a_checkMs, float a_drawMs, std::uint32_t a_draws)
		{
			collectMs.Add(a_collectMs);
			checkMs.Add(a_checkMs);
			drawMs.Add(a_drawMs);
			draws.Add(static_cast<float>(a_draws));
		}
		void Clear()
		{
			collectMs.Clear();
			checkMs.Clear();
			drawMs.Clear();
			draws.Clear();
		}
	};

	/// One light's work in one frame.
	struct LightWork
	{
		const void* light = nullptr;  ///< identity only
		std::uint32_t reference = 0;  ///< the placed light's form ID (0: none)
		bool spot = false;
		bool kept = false;  ///< its kept map was used
		float collectMs = 0.0f;
		float checkMs = 0.0f;
		float drawMs = 0.0f;
		std::uint32_t draws = 0;
	};

	class Window
	{
	public:
		static constexpr std::size_t kLights = 8;  ///< lights told apart in one window; the others count in the frame totals only

		struct Light
		{
			const void* light = nullptr;
			std::uint32_t reference = 0;
			bool spot = false;
			Cost cost;
		};

		/// A frame in which at least one light collected or drew.
		void Add(const LightWork* a_lights, std::size_t a_count)
		{
			LightWork sum;
			for (std::size_t i = 0; i < a_count; ++i) {
				const auto& work = a_lights[i];
				sum.collectMs += work.collectMs;
				sum.checkMs += work.checkMs;
				sum.drawMs += work.drawMs;
				sum.draws += work.draws;
				(work.kept ? kept : plain).Add(work.collectMs, work.checkMs, work.drawMs, work.draws);
				std::size_t slot = 0;
				while (slot < lightCount && perLight[slot].light != work.light)
					++slot;
				if (slot == kLights) {
					++untold;
					continue;
				}
				auto& entry = perLight[slot];
				if (slot == lightCount) {
					++lightCount;
					entry.light = work.light;
					entry.reference = work.reference;
					entry.spot = work.spot;
				}
				entry.cost.Add(work.collectMs, work.checkMs, work.drawMs, work.draws);
			}
			frame.Add(sum.collectMs, sum.checkMs, sum.drawMs, sum.draws);
			lights.Add(static_cast<float>(a_count));
		}
		void Clear()
		{
			frame.Clear();
			plain.Clear();
			kept.Clear();
			lights.Clear();
			for (std::size_t i = 0; i < lightCount; ++i)
				perLight[i].cost.Clear();
			lightCount = 0;
			untold = 0;
		}

		[[nodiscard]] std::uint32_t Frames() const { return lights.Count(); }
		[[nodiscard]] const Cost& Frame() const { return frame; }
		/// One light in one frame: drawn as the game does it, and with its kept map.
		[[nodiscard]] const Cost& Plain() const { return plain; }
		[[nodiscard]] const Cost& Kept() const { return kept; }
		[[nodiscard]] const Series& Lights() const { return lights; }
		[[nodiscard]] std::size_t LightCount() const { return lightCount; }
		[[nodiscard]] const Light& At(std::size_t a_index) const { return perLight[a_index]; }

		/// One line: the scene, then "median / max" per frame, then the same per light, plain against kept.
		[[nodiscard]] std::string Describe(std::string_view a_scene, double a_seconds) const
		{
			const auto cost = [](const Cost& a_cost) {
				return std::format("collect {:.2f} / {:.2f} ms{}, draw {:.2f} / {:.2f} ms, {:.0f} / {:.0f} draws", a_cost.collectMs.Median(), a_cost.collectMs.Max(),
					a_cost.checkMs.Max() > 0.0f ? std::format(" (check {:.2f} / {:.2f})", a_cost.checkMs.Median(), a_cost.checkMs.Max()) : std::string(), a_cost.drawMs.Median(),
					a_cost.drawMs.Max(), a_cost.draws.Median(), a_cost.draws.Max());
			};
			std::string line = std::format("{}, {:.0f} s, {} frames, median / max: {:.0f} / {:.0f} lights, {}", a_scene.empty() ? "?" : a_scene, a_seconds, Frames(),
				lights.Median(), lights.Max(), cost(frame));
			for (std::size_t i = 0; i < lightCount; ++i)
				line += std::format(" | {:08X} {} {} frames: {}", perLight[i].reference, perLight[i].spot ? "spot" : "point", perLight[i].cost.draws.Count(), cost(perLight[i].cost));
			if (kept.draws.Count())
				line += std::format(" | a light drawn the game's way, {} times: {} | with its kept map, {} times: {}", plain.draws.Count(), cost(plain), kept.draws.Count(), cost(kept));
			if (untold)
				line += std::format(" | {} more light-frames in the totals only", untold);
			return line;
		}

	private:
		Cost frame, plain, kept;
		Series lights{ 0.5f };  // whole numbers: a bin's middle rounds to its number
		std::array<Light, kLights> perLight{};
		std::size_t lightCount = 0;
		std::uint32_t untold = 0;
	};
}
