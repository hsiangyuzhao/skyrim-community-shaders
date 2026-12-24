#ifndef COMMON_LAMP_NORMAL_HLSLI
#define COMMON_LAMP_NORMAL_HLSLI
// The surface as the lamps' lighting sees it, one uint per pixel: last frame's G-buffer normals of the same surface around the pixel, as their mean and
// their spread (AONormalPrepCS RT_LAMP_NORMAL writes it before the trace; TracePointLightsCS weighs the lights with it). It decides only how much a light
// counts at the pixel, never where a ray starts or what it hits.
//   bits 0 - 11, 12 - 23  the mean's octahedral direction, 12-bit unorm each (OctNormal.hlsli OctDecodeUnorm12)
//   bits 24 - 31          the spread, 1 - 255 = 0 .. 2; 0 = no such surface last frame (the whole word is 0)
// Includer: Common/OctNormal.hlsli first.

static const float kLampSpreadScale = 127.5;

/// The spread about the mean of unit normals whose mean has the length a_length (Toksvig 2005, "Mipmapping Normal Maps": the variance (1 - l) / l).
float LampSpreadOf(float a_length)
{
	const float l = clamp(a_length, 0.2, 1.0);
	return sqrt((1.0 - l) / l);
}
/// a_oct: the mean's octahedral coordinates in [-1, 1].
uint LampNormalPack(float2 a_oct, float a_spread)
{
	const uint2 o = uint2(round(saturate(a_oct * 0.5 + 0.5) * 4095.0));
	return o.x | (o.y << 12) | (uint(clamp(round(a_spread * kLampSpreadScale), 1.0, 255.0)) << 24);
}
bool LampNormalUnpack(uint a_word, out float3 o_mean, out float o_spread)
{
	o_mean = OctDecodeUnorm12(a_word);
	o_spread = float(a_word >> 24) * (1.0 / kLampSpreadScale);
	return (a_word >> 24) != 0u;
}

#endif  // COMMON_LAMP_NORMAL_HLSLI
