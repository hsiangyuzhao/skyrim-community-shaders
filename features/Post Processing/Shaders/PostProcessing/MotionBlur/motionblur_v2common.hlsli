/**
 * Motion Blur (54o rework) - shared constants of the four new passes.
 *
 * Velocities in the velocity textures are the engine's convention: a UV displacement per rendered frame, current -> previous
 * position ((-0.5, 0.5) x (ndcNow - ndcPrev), Common/MotionBlur.hlsli), a fraction of the screen. They live in render space
 * (54p): every read goes through motionblur_renderspace.hlsli.
 *
 * (54p) Strength in shutter terms: the streak of a moving point is the shutter fraction x its per-frame motion in total (Very Short 1/8
 * ... Very Long 1/2 of a frame). The reconstruction gathers on both sides of a pixel (McGuire et al. 2012, "A Reconstruction Filter
 * for Plausible Motion Blur"; Jimenez 2014, "Next Generation Post Processing in Call of Duty: Advanced Warfare"), so each side
 * reaches half of that: ReachPerMotion = shutter fraction / 2 (the 54o code fed the full vector to each side, twice the label).
 * One clamp: MaxRadiusPx, half the longest streak, a fixed fraction of the output width (resolution-independent).
 */

#ifndef MOTIONBLUR_V2_COMMON
#define MOTIONBLUR_V2_COMMON

#include "PostProcessing/MotionBlur/motionblur_renderspace.hlsli"

cbuffer MotionBlurV2CB : register(b0)
{
	row_major float4x4 InvViewProj;             // the world camera's jittered inverse view-projection (camera-relative world)
	row_major float4x4 ViewProjUnjittered;      // this frame, unjittered
	row_major float4x4 PrevViewProjUnjittered;  // last frame, unjittered, positions relative to last frame's PosAdjust
	float4 CameraDelta;                         // xyz: PosAdjust - PreviousPosAdjust (this frame's world origin minus last frame's)
	float4 Strengths;                           // x: camera rotation, y: camera translation, z: moving objects
	float4 DepthParams;                         // the engine's CameraData: x far, y near, z far - near, w far x near
	float ReachPerMotion;                       // (54p) blur reach on each side per unit of per-frame motion = shutter fraction / 2
	float MaxRadiusPx;                          // (54p) largest reach on each side, output pixels (= tile size): half the longest streak
	uint SampleCount;                           // even, samples per pixel (both directions together)
	uint TileSize;                              // output pixels per tile edge
	uint2 TileCount;
	float SoftZ;  // depth-compare soft extent, game units
	uint Flags;   // (54o rework 3) bit 0: the pre-forward motion-vector and depth copies are this frame's; bit 1: first person
};

/// Raw hardware depth -> linear view depth in game units (SharedData::GetScreenDepth with the same CameraData).
float LinearDepth(float depth)
{
	return DepthParams.w / (-depth * DepthParams.z + DepthParams.x);
}

/// Engine velocity (UV per frame) -> blur reach on each side in output pixels: x half the shutter fraction, clamped to the largest reach.
float2 VelocityToPixels(float2 velocityUV)
{
	float2 v = velocityUV * RSOutputSize * ReachPerMotion;
	float len = length(v);
	return len > MaxRadiusPx ? v * (MaxRadiusPx / len) : v;
}

static const uint kFlagPreForward = 1u;
static const uint kFlagFirstPerson = 2u;

#endif
