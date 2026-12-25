#pragma once
// The CPU's octahedral snorm16 x 2 normal: the one encoder and decoder of the character and world surface records (HLSL: Common/OctNormal.hlsli
// OctDecodeSnorm16, SkinCharactersCS OctEncode).

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace OctNormalCpu
{
	/// std::lround of a float below 2^31, inline (the sum is exact in double).
	inline std::int32_t Round(float a_v) { return static_cast<std::int32_t>(static_cast<double>(a_v) + (a_v < 0.0f ? -0.5 : 0.5)); }

	/// 0 = no normal (a zero vector).
	inline std::uint32_t OctEncode(float a_x, float a_y, float a_z)
	{
		const float l = std::abs(a_x) + std::abs(a_y) + std::abs(a_z);
		if (!(l > 1e-6f))
			return 0u;
		float x = a_x / l, y = a_y / l;
		if (a_z < 0.0f) {
			const float ox = (1.0f - std::abs(y)) * (x >= 0.0f ? 1.0f : -1.0f);
			const float oy = (1.0f - std::abs(x)) * (y >= 0.0f ? 1.0f : -1.0f);
			x = ox;
			y = oy;
		}
		const auto q = [](float v) { return static_cast<std::uint32_t>(static_cast<std::uint16_t>(static_cast<std::int16_t>(Round(std::clamp(v, -1.0f, 1.0f) * 32767.0f)))); };
		return q(x) | (q(y) << 16);
	}
	inline void OctDecode(std::uint32_t a_p, float o_n[3])
	{
		const float ex = static_cast<float>(static_cast<std::int16_t>(a_p & 0xFFFFu)) / 32767.0f;
		const float ey = static_cast<float>(static_cast<std::int16_t>(a_p >> 16)) / 32767.0f;
		float n[3] = { ex, ey, 1.0f - std::abs(ex) - std::abs(ey) };
		const float t = std::max(-n[2], 0.0f);
		n[0] += n[0] >= 0.0f ? -t : t;
		n[1] += n[1] >= 0.0f ? -t : t;
		const float l = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
		for (int i = 0; i < 3; ++i)
			o_n[i] = l > 0.0f ? n[i] / l : 0.0f;
	}
}
