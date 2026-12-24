#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

/**
 * @brief Where a flickering light stands and how far it reaches, without the flicker: the one definition for ray tracing's light sources
 * (PointLights.cpp, R6Producer.cpp) and for the game's light shadow maps (LightShadowCache).
 *
 * The engine flickers a light by moving its local translate around its parent node by at most the LIGH's movement amplitude per axis, and its
 * brightness; Inverse Square Lighting derives the radius from that brightness, so the radius flickers too.
 *
 * Pure (no engine types): tools/light_shadow_record_test.cpp compiles this file.
 */
namespace Util::SteadyLight
{
	/// The light is where the flicker can have put it, seen from its parent node: the node is its rest point.
	[[nodiscard]] inline bool AtRest(const float (&a_local)[3], bool a_hasParent, float a_moveAmplitude)
	{
		const double limit = 2.0 * static_cast<double>(a_moveAmplitude) + 1.0;
		const double local2 = static_cast<double>(a_local[0]) * a_local[0] + static_cast<double>(a_local[1]) * a_local[1] + static_cast<double>(a_local[2]) * a_local[2];
		return a_hasParent && local2 <= limit * limit;
	}

	/// Ray tracing's steady position: the rest point, else an average of the light's own position (a_alpha per call; a jump over 128 units
	/// is taken at once). io_steady is meaningful from the previous call if a_valid. Returns AtRest.
	inline bool Follow(double (&io_steady)[3], bool a_valid, const float (&a_position)[3], const float (&a_local)[3], const float (&a_parentPosition)[3], bool a_hasParent,
		float a_moveAmplitude, double a_alpha)
	{
		if (AtRest(a_local, a_hasParent, a_moveAmplitude)) {
			for (int k = 0; k < 3; ++k)
				io_steady[k] = a_parentPosition[k];
			return true;
		}
		const double raw[3] = { a_position[0], a_position[1], a_position[2] };
		const double x = raw[0] - io_steady[0], y = raw[1] - io_steady[1], z = raw[2] - io_steady[2];
		if (!a_valid || x * x + y * y + z * z > 128.0 * 128.0) {
			std::copy_n(raw, 3, io_steady);
		} else {
			for (int k = 0; k < 3; ++k)
				io_steady[k] += (raw[k] - io_steady[k]) * a_alpha;
		}
		return false;
	}

	/// The radius a light's shadow map is drawn and read with. A radius that never changes is itself. One that does is held on a ladder of
	/// steps kStep apart: the lowest step that covers it, left upwards at once, downwards only after kHoldSeconds below the step under it.
	class HeldRadius
	{
	public:
		static constexpr float kStep = 1.15f;
		static constexpr double kHoldSeconds = 10.0;

		/// a_seconds: any clock that does not go back. A radius that is no positive number is returned as it is.
		float Update(float a_radius, double a_seconds)
		{
			if (!(a_radius > 0.0f) || !std::isfinite(a_radius))
				return a_radius;
			if (first == 0.0f)
				first = a_radius;
			if (!varies) {
				if (a_radius == first)
					return a_radius;
				varies = true;
				held = StepOver(std::max(a_radius, first));
				lowSince = a_seconds;
				lowMax = 0.0f;
			}
			if (a_radius > held) {
				held = StepOver(a_radius);
				lowSince = a_seconds;
				lowMax = 0.0f;
			} else if (a_radius * kStep >= held) {
				lowSince = a_seconds;
				lowMax = 0.0f;
			} else {
				lowMax = std::max(lowMax, a_radius);
				if (a_seconds - lowSince >= kHoldSeconds) {
					held = StepOver(lowMax);
					lowSince = a_seconds;
					lowMax = 0.0f;
				}
			}
			return held;
		}

	private:
		static float StepOver(float a_radius)
		{
			const double steps = std::ceil(std::log(static_cast<double>(a_radius)) / std::log(static_cast<double>(kStep)));
			return std::max(static_cast<float>(std::pow(static_cast<double>(kStep), steps)), a_radius);
		}

		float first = 0.0f;
		float held = 0.0f;
		float lowMax = 0.0f;  // the largest radius since lowSince
		double lowSince = 0.0;
		bool varies = false;
	};
}
