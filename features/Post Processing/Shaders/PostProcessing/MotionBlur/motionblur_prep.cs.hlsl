/**
 * Motion Blur (54o) - camera / object split ("Camera Motion: Rotation Only (new)").
 *
 * The G-buffer motion vector holds camera rotation, camera translation and object motion summed together, so running forward blurs
 * the whole scene ahead (a radial zoom field). The camera's own contribution is rebuilt from depth with the same matrices the
 * G-buffer vectors were written with (the world camera's PerFrame, captured right after the world batches draw):
 *   - full camera motion: reproject the pixel's static world point (rebased by CameraDelta = PosAdjust - PreviousPosAdjust) with last
 *     frame's unjittered view-projection;
 *   - (V2 M2) camera motion relative to the player ("turning"): reproject it rebased by CameraDelta - PlayerDelta, i.e. as if the world had
 *     moved along with the player since last frame. In first person the camera rides on the player, so this is the camera's turn; in third
 *     person, orbiting the camera around a standing player moves the camera on a circle, and the player at the centre of that circle barely
 *     moves on screen (54p reprojected about the eye instead: a pure rotation, which blurred the player as if the camera had turned in place);
 *   - the player's own motion ("walking", running, riding) = full camera - relative; object = G-buffer vector - full camera.
 *   PlayerDelta comes from UpscalingCamera::WorldCamera, recorded in the same frames as the matrices (MotionBlur::DrawRework).
 * Precedent: Unity HDRP Motion Blur "Camera Clamp Mode" (camera motion handled apart from object motion, from a depth-reprojected camera
 * vector); Unreal's split of camera motion blur (depth reprojection of static pixels) from per-object velocity.
 *
 * Static pixels (object part under half an output pixel) get relative x Strengths.x + player motion x Strengths.y. Pixels that move on
 * their own keep their full screen motion x Strengths.z, as Unreal's per-object velocity does: an additive split would also subtract
 * the camera's translation from things carried with the camera (first-person hands, a horse's head, a companion walking alongside)
 * and blur them by motion they do not have on screen. The 0.5 -> 1.5 px ramp between the two is this file's choice (medium confidence).
 *
 * Output: a velocity texture in the engine's convention (UV per frame), so either reconstruction can read it.
 *
 * (54p) Render space: one thread per valid render texel (motionblur_renderspace.hlsli). The motion vectors and the depth are read at the
 * same render texel through the helper; the depth is the pre-upscale final depth (kMAIN_COPY after UpscaleDepth, kMAIN at render scale 1),
 * so vector and depth always describe the same screen point. The output keeps the motion-vector texture layout (valid render rectangle).
 */

#include "PostProcessing/MotionBlur/motionblur_v2common.hlsli"

Texture2D<float4> TexVelocity : register(t0);     // the G-buffer motion vectors (kMOTION_VECTOR)
Texture2D<float> TexDepth : register(t1);         // (54o rework 2) the final scene depth, water and depth-writing forward passes included (54p: pre-upscale, render space)
Texture2D<float4> TexVelocityPre : register(t2);  // (54o rework 3) the motion vectors when kPOST_ZPREPASS_COPY was taken (before water and forward passes)
Texture2D<float> TexDepthPre : register(t3);      // (54o rework 3) kPOST_ZPREPASS_COPY

// (54o rework 3) Ray Tracing's view-model distance (TraceReflectCS / TraceAOCS kFirstPersonNear): in first person, a surface nearer than this
// that was drawn after the depth copy is the first-person view model (arms, weapon). The first-person pass writes kMAIN with the world
// projection (Ray Tracing reconstructs those pixels with the same InvViewProj), so this distance is measured the same way here.
static const float kFirstPersonNear = 96.0f;
RWTexture2D<float2> RWTexVelocity : register(u0);

float2 ProjectNDC(float4x4 m, float3 p, out bool valid)
{
	float4 clip = mul(m, float4(p, 1.0f));
	valid = clip.w > 1e-6f;
	return clip.xy / (valid ? clip.w : 1.0f);
}

/// Engine motion-vector convention: current -> previous position, UV per frame.
float2 FlowOf(float2 ndcNow, float2 ndcPrev)
{
	return float2(-0.5f, 0.5f) * (ndcNow - ndcPrev);
}

[numthreads(8, 8, 1)] void main(uint3 DTid : SV_DispatchThreadID) {
	if (any(DTid.xy >= MBRenderTexelCount()))
		return;

	const uint2 texel = DTid.xy;
	float2 mv = MBLoad(TexVelocity, texel).xy;
	float2 uv = MBScreenUVOfRenderTexel(texel);
	float depth = MBLoad(TexDepth, texel);
	float4 positionWS = mul(InvViewProj, float4(2.0f * uv.x - 1.0f, 1.0f - 2.0f * uv.y, depth, 1.0f));
	positionWS.xyz /= positionWS.w;

	// (54o rework 3) What wrote this pixel, from the copies taken before water and the forward passes (Flags kFlagPreForward: this frame's):
	//  - depthless: the depth is the one before the forward passes but the motion vector changed afterwards: a pass gave this pixel motion and
	//    no depth (a blended effect). Only these pixels may take the epipolar test below;
	//  - view model: first person, a surface drawn after the copy, nearer than kFirstPersonNear: it moves with the camera; it keeps its own
	//    motion vector (as a moving object), whatever the camera does.
	const bool preForward = (Flags & kFlagPreForward) != 0u;
	const float depthPre = preForward ? MBLoad(TexDepthPre, texel) : depth;
	const float2 mvPre = preForward ? MBLoad(TexVelocityPre, texel).xy : mv;
	const bool depthless = preForward && depth == depthPre && any(mv != mvPre);
	const bool viewModel = (Flags & kFlagFirstPerson) != 0u && depth != depthPre && length(positionWS.xyz) < kFirstPersonNear;

	// (V2 M2) The camera's motion relative to the player: the static point rebased by the camera's move minus the player's.
	const float3 relativeDelta = CameraDelta.xyz - PlayerDelta.xyz;
	bool validNow, validRel, validFull;
	float2 ndcNow = ProjectNDC(ViewProjUnjittered, positionWS.xyz, validNow);
	float2 relative = FlowOf(ndcNow, ProjectNDC(PrevViewProjUnjittered, positionWS.xyz + relativeDelta, validRel));
	float2 camera = relative;  // the sky (depth 1) is at infinity: no translation
	validFull = true;
	[branch] if (depth < 1.0f)
	{
		camera = FlowOf(ndcNow, ProjectNDC(PrevViewProjUnjittered, positionWS.xyz + CameraDelta.xyz, validFull));
	}

	float2 result = mv * Strengths.z;
	[branch] if (validNow && validRel && validFull && !viewModel)
	{
		float2 translation = camera - relative;
		float2 object = mv - camera;

		// (54o rework 2) Surfaces the depth buffer does not hold. The depth here is the final scene depth (water and every depth-writing forward
		// pass included), but blended effects write motion vectors without depth, so the depth under them is the background's. For such a pixel
		// "mv - camera(depth)" is large whenever the camera moves, and a static effect would be blurred by forward motion.
		// Epipolar constraint (static-scene motion segmentation, e.g. Irani & Anandan 1998 "A Unified Approach to Moving Object Detection in
		// 2D and 3D Scenes"): every static point on this pixel's ray moves with the camera along one line in the image (the projection of the ray
		// translated by the camera move), by an amount set by its distance. The line is taken through two static points of the ray: the
		// depth-buffer surface (camera) and the point at half its distance (ndcHalf). A vector on the line, on the near side of the depth-buffer
		// surface (a static surface IN FRONT of the depth-buffer one: something that wrote no depth), is that surface's own camera flow, not object
		// motion. Behind the depth-buffer surface nothing can be seen, so those are left to the depth test above. Confidence medium: a moving
		// object travelling exactly along this line while the camera also translates, with no depth of its own, is read as static.
		// (V2 M2) The near surface's split is computed at its own distance: its camera flow is the point on the line, its motion relative to the
		// player is the reprojection of that point rebased by CameraDelta - PlayerDelta.
		const float distance = max(length(positionWS.xyz), 1e-3f);
		const float3 direction = positionWS.xyz / distance;
		bool validHalf;
		float2 ndcHalf = ProjectNDC(PrevViewProjUnjittered, 0.5f * positionWS.xyz + CameraDelta.xyz, validHalf);
		float2 lineDir = FlowOf(ndcNow, ndcHalf) - camera;  // camera flow from the depth-buffer surface to half its distance
		float lineLen2 = dot(lineDir, lineDir);
		[branch] if (depthless && validHalf && lineLen2 * dot(RSOutputSize, RSOutputSize) > 1e-4f)
		{
			float2 residual = mv - camera;
			float k = dot(residual, lineDir) / lineLen2;
			float2 offLine = residual - max(k, 0.0f) * lineDir;
			float2 foot = camera + k * lineDir;  // the camera flow of the static point of the ray the vector points to
			// Inverse distance s of that point: last frame's clip position of (direction / s + CameraDelta) is A + s B up to scale, a line in
			// the image; solve for s along it (exact: the foot lies on that line).
			float4 A = mul(PrevViewProjUnjittered, float4(direction, 0.0f));
			float4 B = mul(PrevViewProjUnjittered, float4(CameraDelta.xyz, 1.0f));
			float2 u = normalize(lineDir * float2(2.0f, -2.0f));  // the line's direction in last frame's NDC
			float qu = dot(ndcNow - foot * float2(-2.0f, 2.0f), u);
			float denominator = dot(B.xy, u) - qu * B.w;
			float s = abs(denominator) > 1e-12f ? (qu * A.w - dot(A.xy, u)) / denominator : -1.0f;
			// In front of the depth-buffer surface by more than 2 % of its inverse distance (+1e-5 per unit), as 54o's test.
			[branch] if (s > 1.02f / distance + 1e-5f && length(offLine * RSOutputSize) < length(object * RSOutputSize))
			{
				bool validFront;
				float2 relativeFront = FlowOf(ndcNow, ProjectNDC(PrevViewProjUnjittered, direction / s + relativeDelta, validFront));
				[flatten] if (validFront)
				{
					relative = relativeFront;
					translation = foot - relativeFront;
					object = offLine;
				}
			}
		}

		float objectPx = length(object * RSOutputSize);
		float moving = saturate(objectPx - 0.5f);  // 0 at <= 0.5 output px of own motion, 1 at >= 1.5 px
		float2 staticPart = relative * Strengths.x + translation * Strengths.y;
		result = lerp(staticPart, mv * Strengths.z, moving);
	}
	RWTexVelocity[texel] = result;
}
