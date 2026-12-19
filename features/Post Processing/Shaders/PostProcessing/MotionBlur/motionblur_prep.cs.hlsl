/**
 * Motion Blur (54o) - camera / object split ("Camera Motion: Rotation Only (new)").
 *
 * The G-buffer motion vector holds camera rotation, camera translation and object motion summed together, so running forward blurs
 * the whole scene ahead (a radial zoom field). The camera's own contribution is rebuilt from depth with the same matrices the
 * G-buffer vectors were written with (the world camera's PerFrame, captured right after the world batches draw):
 *   - full camera motion: reproject the pixel's static world point (rebased by PosAdjust - PreviousPosAdjust) with last frame's
 *     unjittered view-projection;
 *   - rotation only: reproject it without the rebase, i.e. with last frame's view rotation from this frame's eye position (the
 *     engine's world is eye-relative; this is the expression DeferredCompositeCS uses for the sky, which is at infinity);
 *   - translation = full camera - rotation; object = G-buffer vector - full camera.
 * Precedent: Unity HDRP Motion Blur "Camera Clamp Mode" (rotation / translation handled separately, from a depth-reprojected camera
 * vector); Unreal's split of camera motion blur (depth reprojection of static pixels) from per-object velocity.
 *
 * Static pixels (object part under half an output pixel) get rotation x Strengths.x + translation x Strengths.y. Pixels that move on
 * their own keep their full screen motion x Strengths.z, as Unreal's per-object velocity does: an additive split would also subtract
 * the camera's translation from things carried with the camera (first-person hands, a horse's head, a companion walking alongside)
 * and blur them by motion they do not have on screen. The 0.5 -> 1.5 px ramp between the two is this file's choice (medium confidence).
 *
 * Output: a velocity texture in the engine's convention (UV per frame), so either reconstruction can read it.
 */

#include "PostProcessing/MotionBlur/motionblur_v2common.hlsli"

Texture2D<float4> TexVelocity : register(t0);  // the G-buffer motion vectors (kMOTION_VECTOR)
Texture2D<float> TexDepth : register(t1);      // kPOST_ZPREPASS_COPY
RWTexture2D<float2> RWTexVelocity : register(u0);

float2 ProjectNDC(float4x4 m, float3 p, out bool valid)
{
	float4 clip = mul(m, float4(p, 1.0f));
	valid = clip.w > 1e-6f;
	return clip.xy / (valid ? clip.w : 1.0f);
}

[numthreads(8, 8, 1)] void main(uint3 DTid : SV_DispatchThreadID) {
	if (any(DTid.xy >= (uint2)VelocitySize))
		return;

	float2 mv = TexVelocity[DTid.xy].xy;
	float2 uv = (DTid.xy + 0.5f) / VelocitySize;
	uint2 depthSize;
	TexDepth.GetDimensions(depthSize.x, depthSize.y);
	float depth = TexDepth[min((uint2)(uv * depthSize), depthSize - 1)];  // same texel when the two sizes match
	float4 positionWS = mul(InvViewProj, float4(2.0f * uv.x - 1.0f, 1.0f - 2.0f * uv.y, depth, 1.0f));
	positionWS.xyz /= positionWS.w;

	bool validNow, validRot, validFull;
	float2 ndcNow = ProjectNDC(ViewProjUnjittered, positionWS.xyz, validNow);
	float2 ndcRot = ProjectNDC(PrevViewProjUnjittered, positionWS.xyz, validRot);
	float2 rotation = float2(-0.5f, 0.5f) * (ndcNow - ndcRot);
	float2 camera = rotation;  // the sky (depth 1) is at infinity: no translation
	validFull = true;
	[branch] if (depth < 1.0f)
	{
		float2 ndcFull = ProjectNDC(PrevViewProjUnjittered, positionWS.xyz + CameraDelta.xyz, validFull);
		camera = float2(-0.5f, 0.5f) * (ndcNow - ndcFull);
	}

	float2 result = mv * Strengths.z;
	[branch] if (validNow && validRot && validFull)
	{
		float2 translation = camera - rotation;
		float2 object = mv - camera;
		float objectPx = length(object * OutputSize);
		float moving = saturate(objectPx - 0.5f);  // 0 at <= 0.5 output px of own motion, 1 at >= 1.5 px
		float2 staticPart = rotation * Strengths.x + translation * Strengths.y;
		result = lerp(staticPart, mv * Strengths.z, moving);
	}
	RWTexVelocity[DTid.xy] = result;
}
