/**
 * Motion Blur (54o rework) - shared constants of the four new passes.
 *
 * Velocities in the velocity textures are the engine's convention: a UV displacement per rendered frame, current -> previous
 * position ((-0.5, 0.5) x (ndcNow - ndcPrev), Common/MotionBlur.hlsli), a fraction of the screen. They live in render space
 * (54p): every read goes through motionblur_renderspace.hlsli.
 *
 * (V2 M1/M3) Strength in exposure terms: the streak of a moving point is its per-frame motion x (exposure time / the frame's real time,
 * at most 1), i.e. its on-screen speed x the exposure time, the same at any frame rate (MotionBlurParams::ExposureFraction, on the CPU).
 * The reconstruction gathers on both sides of a pixel (McGuire et al. 2012, "A Reconstruction Filter for Plausible Motion Blur";
 * Jimenez 2014, "Next Generation Post Processing in Call of Duty: Advanced Warfare"), so each side reaches half of that:
 * ReachPerFrameMotion = exposure fraction / 2. One clamp: MaxRadiusPx, half the longest streak, a fixed fraction of the output width
 * (resolution-independent).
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
	float4 PlayerDelta;                         // (V2 M2) xyz: the player's position this frame minus last frame's (same frames as the matrices)
	float4 Strengths;                           // x: camera motion relative to the player, y: the player's own motion, z: moving objects
	float4 DepthParams;                         // the engine's CameraData: x far, y near, z far - near, w far x near
	float ReachPerFrameMotion;                  // (V2 M1) blur reach on each side per unit of per-frame motion = exposure fraction / 2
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

/// Engine velocity (UV per frame) -> blur reach on each side in output pixels: x half the exposure fraction, clamped to the largest reach.
float2 VelocityToPixels(float2 velocityUV)
{
	float2 v = velocityUV * RSOutputSize * ReachPerFrameMotion;
	float len = length(v);
	return len > MaxRadiusPx ? v * (MaxRadiusPx / len) : v;
}

static const uint kFlagPreForward = 1u;
static const uint kFlagFirstPerson = 2u;

#endif
