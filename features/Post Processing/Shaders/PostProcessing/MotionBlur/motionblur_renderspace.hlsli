/**
 * Motion Blur (54p) - the one render-space helper. Every motion-vector and pre-upscale depth read of every motion blur pass goes
 * through the functions below; no pass may index or sample those textures itself.
 *
 * With DLSS / FSR at a render scale below 1 the motion vectors and the pre-upscale depth sit in the top-left render rectangle of
 * output-sized textures (reviews\motion-blur-dlss-54o-2026-12-20.md section 0). The constants come from one CPU computation,
 * RenderSpace::Compute / MakeShaderConstants (src\Features\Upscaling\RenderSpace.h), the same one the "Motion Vectors (Game)" debug
 * view uses, with the upscaler's render size of this frame. At render scale 1 (native, DLAA, TAA) every function below is the
 * identity on the addresses the passes used before.
 *
 * Screen UV: 0..1 over the output (= over the render rectangle). Output pixel: the colour buffer. Render texel: the render-space
 * textures, valid in [0, RenderSize).
 */

#ifndef MOTIONBLUR_RENDERSPACE
#define MOTIONBLUR_RENDERSPACE

cbuffer MotionBlurRenderSpaceCB : register(b1)
{
	float2 RSOutputSize;      // output pixels
	float2 RSRenderSize;      // render texels: the valid rectangle
	float2 RSRenderUVScale;   // RenderSize / texture size
	float2 RSOutputToRender;  // RenderSize / OutputSize
};

/// The number of valid render texels (the dispatch domain of a pass that writes render space).
uint2 MBRenderTexelCount()
{
	return (uint2)RSRenderSize;
}

/// Screen UV -> UV in a render-space texture. Clamped half a render texel inside the valid rectangle (edge leak guard): no point or
/// bilinear tap can reach the empty right / bottom part of the texture.
float2 MBRenderUV(float2 screenUV)
{
	const float2 halfTexel = 0.5f / RSRenderSize;
	return clamp(screenUV, halfTexel, 1.0f - halfTexel) * RSRenderUVScale;
}

/// Render texel -> screen UV of its centre.
float2 MBScreenUVOfRenderTexel(uint2 texel)
{
	return (texel + 0.5f) / RSRenderSize;
}

/// Output pixel -> the render texel under its centre.
uint2 MBRenderTexelOfOutputPixel(uint2 pixel)
{
	return min((uint2)((pixel + 0.5f) * RSOutputToRender), (uint2)RSRenderSize - 1);
}

/// Output pixel range [o0, o1) -> the render texels [r0, r1) under it, at least one.
void MBRenderTexelsOfOutputRange(float2 o0, float2 o1, out uint2 r0, out uint2 r1)
{
	r0 = min((uint2)floor(o0 * RSOutputToRender), (uint2)RSRenderSize - 1);
	r1 = clamp((uint2)ceil(o1 * RSOutputToRender), r0 + 1, (uint2)RSRenderSize);
}

// ---- The reads. Loads take a render texel (clamped to the valid rectangle), samples a screen UV. ----------------------------------

float4 MBLoad(Texture2D<float4> tex, uint2 texel)
{
	return tex[min(texel, (uint2)RSRenderSize - 1)];
}

float2 MBLoad(Texture2D<float2> tex, uint2 texel)
{
	return tex[min(texel, (uint2)RSRenderSize - 1)];
}

float MBLoad(Texture2D<float> tex, uint2 texel)
{
	return tex[min(texel, (uint2)RSRenderSize - 1)];
}

float4 MBSample(Texture2D<float4> tex, SamplerState samp, float2 screenUV)
{
	return tex.SampleLevel(samp, MBRenderUV(screenUV), 0);
}

float2 MBSample(Texture2D<float2> tex, SamplerState samp, float2 screenUV)
{
	return tex.SampleLevel(samp, MBRenderUV(screenUV), 0);
}

float MBSample(Texture2D<float> tex, SamplerState samp, float2 screenUV)
{
	return tex.SampleLevel(samp, MBRenderUV(screenUV), 0);
}

#endif
