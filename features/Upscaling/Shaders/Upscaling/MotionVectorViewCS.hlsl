// (54a) Upscaling > Advanced > Diagnostics > "Debug View: Motion Vectors (Game)" (src/Features/Upscaling/MotionVectors.cpp).
// The game's kMOTION_VECTOR of this frame (render resolution), drawn over the scene after upscaling and before post-processing.
// A vector is the UV offset from this frame's position to last frame's (Common/MotionBlur.hlsli), so the on-screen motion
// is its negative. Grey (with a little of the scene's luminance) = no motion; the hue gives the direction of motion
// (screen right = red, up = yellow-green, left = cyan, down = blue-magenta), the saturation the speed on a log scale
// (full at FullScalePixels render pixels per frame). NaN / infinite vectors are white.

cbuffer MotionViewCB : register(b0)
{
	uint2 OutputSize;
	uint2 RenderSize;
	float2 OutputToRender;
	float FullScalePixels;
	float pad0;
};

Texture2D<float2> MotionVectors : register(t0);
RWTexture2D<float4> Scene : register(u0);

float3 HueToRgb(float hue)
{
	return saturate(abs(frac(hue + float3(0.0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0) - 1.0);
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= OutputSize))
		return;

	const uint2 source = min(uint2(float2(dtid.xy) * OutputToRender), RenderSize - 1);
	const float2 mv = MotionVectors[source];
	const float4 scene = Scene[dtid.xy];
	const float luma = max(dot(scene.rgb, float3(0.2126, 0.7152, 0.0722)), 0.0);
	const float grey = 0.05 + 0.25 * (luma / (1.0 + luma));

	float3 color;
	// NaN / infinite: all exponent bits set (isnan() is folded away by fxc without /Gis).
	if (any((asuint(mv) & 0x7f800000u) == 0x7f800000u)) {
		color = 1.0.xxx;
	} else {
		const float2 motion = -mv * float2(RenderSize);  // render pixels this frame, y down
		const float speed = length(motion);
		const float hue = atan2(-motion.y, motion.x) * (0.5 / 3.14159265) + 1.0;
		const float strength = saturate(log2(1.0 + speed) / log2(1.0 + FullScalePixels));
		color = lerp(grey.xxx, HueToRgb(hue) * (0.35 + 0.65 * strength), strength);
	}
	Scene[dtid.xy] = float4(color, scene.a);
}
