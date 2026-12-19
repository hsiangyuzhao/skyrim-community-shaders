/**
 * Motion Blur (54o rework) - shared constants of the four new passes.
 *
 * Velocities in the velocity textures are the engine's convention: a UV displacement per rendered frame, current -> previous
 * position ((-0.5, 0.5) x (ndcNow - ndcPrev), Common/MotionBlur.hlsli). The reconstruction converts them to output pixels:
 * length = per-frame pixel motion x shutter fraction, clamped to MaxRadiusPx (McGuire et al. 2012, "A Reconstruction Filter for
 * Plausible Motion Blur"; Jimenez 2014, "Next Generation Post Processing in Call of Duty: Advanced Warfare").
 */

#ifndef MOTIONBLUR_V2_COMMON
#define MOTIONBLUR_V2_COMMON

cbuffer MotionBlurV2CB : register(b0)
{
	row_major float4x4 InvViewProj;             // the world camera's jittered inverse view-projection (camera-relative world)
	row_major float4x4 ViewProjUnjittered;      // this frame, unjittered
	row_major float4x4 PrevViewProjUnjittered;  // last frame, unjittered, positions relative to last frame's PosAdjust
	float4 CameraDelta;                         // xyz: PosAdjust - PreviousPosAdjust (this frame's world origin minus last frame's)
	float4 Strengths;                           // x: camera rotation, y: camera translation, z: moving objects
	float4 DepthParams;                         // the engine's CameraData: x far, y near, z far - near, w far x near
	float2 OutputSize;                          // the colour buffer (output resolution)
	float2 VelocitySize;                        // the velocity / depth textures (render resolution)
	float ShutterFraction;                      // fraction of the per-frame motion the shutter is open for
	float MaxRadiusPx;                          // largest blur radius, output pixels (= tile size)
	uint SampleCount;                           // even, samples per pixel (both directions together)
	uint TileSize;                              // output pixels per tile edge
	uint2 TileCount;
	float SoftZ;                                // depth-compare soft extent, game units
	uint Flags;                                 // (54o rework 3) bit 0: the pre-forward motion-vector and depth copies are this frame's; bit 1: first person
};

/// Raw hardware depth -> linear view depth in game units (SharedData::GetScreenDepth with the same CameraData).
float LinearDepth(float depth)
{
	return DepthParams.w / (-depth * DepthParams.z + DepthParams.x);
}

/// Engine velocity (UV per frame) -> blur vector in output pixels: x shutter fraction, length clamped to the largest radius.
float2 VelocityToPixels(float2 velocityUV)
{
	float2 v = velocityUV * OutputSize * ShutterFraction;
	float len = length(v);
	return len > MaxRadiusPx ? v * (MaxRadiusPx / len) : v;
}

static const uint kFlagPreForward = 1u;
static const uint kFlagFirstPerson = 2u;

#endif
