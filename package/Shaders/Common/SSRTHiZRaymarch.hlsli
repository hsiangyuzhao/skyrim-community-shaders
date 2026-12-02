#ifndef __SSRT_HIZ_RAYMARCH_HLSLI__
#define __SSRT_HIZ_RAYMARCH_HLSLI__

// (52f) The Hi-Z ray march and hit validation of Screen Space Ray Tracing (moved verbatim out of
// ScreenSpaceRayTracing/ssrt_raymarch.hlsl, which includes it at the same place, so its code is unchanged), shared with the
// water reflection tracer in ISReflectionsRayTracing.hlsl. This file declares no registers. The includer provides, before
// the #include:
//   Texture2D<float> DepthTextureMips      the Hi-Z pyramid (min depth per level, far plane 1.0 outside the render sub-rect)
//   SSRT_FLOAT_MAX, SSRT_OPTION_INVERTED_DEPTH (0), SSRT_DEPTH_HIERARCHY_MAX_MIP (top built level), SSRT_SELF_HIT_TEXELS
//   void GetNormalRoughness(uint2 texel, out float3 normalVS, out float roughness)   (back-face test in SSRT_ValidateHit)
// and Common/FrameBuffer.hlsli.

float3 ProjectPosition(float3 origin, float4x4 mat)
{
    float4 projected = mul(mat, float4(origin, 1));
    projected.xyz /= projected.w;
    projected.xy = 0.5 * projected.xy + 0.5;
    projected.y = (1 - projected.y);
    return projected.xyz;
}

// Origin and direction must be in the same space and mat must be able to transform from that space into clip space.
float3 ProjectDirection(float3 origin, float3 direction, float3 screen_space_origin, float4x4 mat) 
{
    float3 offsetted = ProjectPosition(origin + direction, mat);
    return offsetted - screen_space_origin;
}

float3 InvProjectPosition(float3 coord, float4x4 mat) 
{
    coord.y = (1 - coord.y);
    coord.xy = 2 * coord.xy - 1;
    float4 projected = mul(mat, float4(coord, 1));
    projected.xyz /= projected.w;
    return projected.xyz;
}

float2 SSRT_GetMipResolution(float2 screen_dimensions, int mip_level)
{
    // (audit P9) exp2(-mip) instead of pow(0.5, mip): identical result (fxc lowers
    // pow(0.5, x) to exp2(x * log2(0.5)) anyway) but says what is meant and drops the
    // multiply.
    return screen_dimensions * exp2(-float(mip_level));
}

float SSRT_LoadDepth(int2 pixel_coordinate, int mip)
{
    return DepthTextureMips.Load(int3(pixel_coordinate, mip /* + pc.depth_mip_bias*/)).x;
}

float3 SSRT_ScreenSpaceToViewSpace(float3 screen_space_position, uint eyeIndex)
{
    return InvProjectPosition(screen_space_position, FrameBuffer::CameraProjInverse[eyeIndex]);
}

void SSRT_InitialAdvanceRay(float3     origin,
                                float3     direction,
                                float3     inv_direction,
                                float2     current_mip_resolution,
                                float2     current_mip_resolution_inv,
                                float2     floor_offset,
                                float2     uv_offset,
                                out float3 position,
                                out float  current_t)
{
    float2 current_mip_position = current_mip_resolution * origin.xy;

    // Intersect ray with the half box that is pointing away from the ray origin.
    float2 xy_plane = floor(current_mip_position) + floor_offset;
    xy_plane        = xy_plane * current_mip_resolution_inv + uv_offset;

    // o + d * t = p' => t = (p' - o) / d
    float2 t  = xy_plane * inv_direction.xy - origin.xy * inv_direction.xy;
    current_t = min(t.x, t.y);
    position  = origin + current_t * direction;
}

bool SSRT_AdvanceRay(float3       origin,
                         float3       direction,
                         float3       inv_direction,
                         float2       current_mip_position,
                         float2       current_mip_resolution_inv,
                         uint         current_mip_level,
                         float2       floor_offset,
                         float2       uv_offset,
                         float        surface_z,
                         // (audit P9) `thickness` used to be passed here and never read
                         inout float3 position,
                         inout float  current_t)
{
    // Create boundary planes
    float2 xy_plane        = floor(current_mip_position) + floor_offset;
    xy_plane               = xy_plane * current_mip_resolution_inv + uv_offset;
    float3 boundary_planes = float3(xy_plane, surface_z);

    // Intersect ray with the half box that is pointing away from the ray origin.
    // o + d * t = p' => t = (p' - o) / d
    float3 t = boundary_planes * inv_direction - origin * inv_direction;

    // Prevent using z plane when shooting out of the depth buffer.
#if SSRT_OPTION_INVERTED_DEPTH
    t.z = direction.z < 0 ? t.z : SSRT_FLOAT_MAX;
#else
    t.z = direction.z > 0 ? t.z : SSRT_FLOAT_MAX;
#endif

    // Choose nearest intersection with a boundary.
    float t_min = min(min(t.x, t.y), t.z);

#if SSRT_OPTION_INVERTED_DEPTH
    // Larger z means closer to the camera.
    bool above_surface = surface_z < position.z;
#else
    // Smaller z means closer to the camera.
    bool above_surface = surface_z > position.z;
#endif

    // Decide whether we are able to advance the ray until we hit the xy boundaries or if we had to clamp it at the surface.
    // We use the asuint comparison to avoid NaN / Inf logic, also we actually care about bitwise equality here to see if t_min is the t.z we fed into the min3 above.
    bool skipped_tile = asuint(t_min) != asuint(t.z) && above_surface;

    // Make sure to only advance the ray if we're still above the surface.
    current_t = above_surface ? t_min : current_t;

    // Advance ray
    position = origin + current_t * direction;

    return skipped_tile;
}

// Requires origin and direction of the ray to be in screen space [0, 1] x [0, 1]
float3 SSRT_HierarchicalRaymarch(float3 origin, float3 direction, bool is_mirror, float2 screen_size, int most_detailed_mip, float roughness, float thickness,
                                     uint max_traversal_intersections, out bool valid_hit, out uint _num_iters) {
    const float3 inv_direction = abs(direction) > float(1.0e-12) ? float(1.0) / direction : SSRT_FLOAT_MAX;

    // Start on mip with highest detail.
    int current_mip = most_detailed_mip;

    // Could recompute these every iteration, but it's faster to hoist them out and update them.
    float2 current_mip_resolution     = SSRT_GetMipResolution(screen_size, current_mip);
    float2 current_mip_resolution_inv = rcp(current_mip_resolution);

    // Offset to the bounding boxes uv space to intersect the ray with the center of the next pixel.
    // This means we ever so slightly over shoot into the next region.
    float2 uv_offset = 0.005 * exp2(most_detailed_mip) / screen_size;
    uv_offset        = direction.xy < 0 ? -uv_offset : uv_offset;

    // Offset applied depending on current mip resolution to move the boundary to the left/right upper/lower border depending on ray direction.
    float2 floor_offset = direction.xy < 0 ? 0 : 1;


    // Initially advance ray to avoid immediate self intersections.
    float  current_t;
    float3 position;
    SSRT_InitialAdvanceRay(origin, direction, inv_direction, current_mip_resolution, current_mip_resolution_inv, floor_offset, uv_offset, position, current_t);

    _num_iters                     = uint(0);
    while (_num_iters < max_traversal_intersections && current_mip >= most_detailed_mip) {
        if (any(position.xy > float2(1.0, 1.0)) || any(position.xy < float2(0.0, 0.0))) break;
        // (audit #21) Was `#ifdef SSRT_INVERTED_DEPTH_RANGE` -- a third spelling of the
        // macro the rest of the file calls SSRT_OPTION_INVERTED_DEPTH -- guarding
        // `f32(1.0e-6)`, which is not HLSL (it is a leftover from the FidelityFX source
        // this was ported from). Never compiled because the name never matched; unified
        // and made legal so enabling the option is not an instant build break.
#if SSRT_OPTION_INVERTED_DEPTH
        if (position.z < float(1.0e-6)) break;
#else
        if (position.z > float(1.0) - float(1.0e-6)) break;
#endif

        float2 current_mip_position = current_mip_resolution * position.xy;
        // (audit #7) No rescale: `screen_size` is the render extent, so a texel coordinate
        // on this mip's traversal grid is already a texel coordinate inside the pyramid's
        // valid area at this mip.
        float  surface_z            = SSRT_LoadDepth(current_mip_position, current_mip);
        bool skipped_tile =
            SSRT_AdvanceRay(origin, direction, inv_direction, current_mip_position, current_mip_resolution_inv, current_mip, floor_offset, uv_offset, surface_z, position, current_t);
        bool nextMipIsOutOfRange = skipped_tile && (current_mip >= SSRT_DEPTH_HIERARCHY_MAX_MIP);
        if (!nextMipIsOutOfRange)
        {
            current_mip += skipped_tile ? 1 : -1;
            current_mip_resolution *= skipped_tile ? 0.5 : 2;
            current_mip_resolution_inv *= skipped_tile ? 2 : 0.5;
        }
        ++_num_iters;
    }

    // (audit #9) `_num_iters <= max_traversal_intersections` was tautologically true --
    // the loop condition is `<`, so the counter can never exceed the limit -- which made
    // every ray report a hit. Rays that ran out of iterations mid-flight, left the
    // screen, or reached the far plane were then handed to SSRT_ValidateHit(), where a
    // far-plane stop in particular yields distance ~= 0 against the equally-far surface
    // depth and therefore confidence ~= 1, i.e. sky colour sampled as if it were a real
    // hit.
    //
    // The traversal descends below `most_detailed_mip` only via the
    // `current_mip += skipped_tile ? 1 : -1` step taken when a tile is *not* skipped at
    // the finest level, which is precisely the definition of an intersection. Every
    // other exit -- the two `break`s and iteration exhaustion -- leaves
    // current_mip >= most_detailed_mip because the loop condition still held. So the
    // final mip alone is an exact hit/miss discriminator, and unlike an iteration-count
    // test it does not reject a genuine hit found on the very last iteration.
    valid_hit = (current_mip < most_detailed_mip);

    return position;
}

float SSRT_ValidateHit(float3 hit, float2 uv, float3 world_space_ray_direction, float2 screen_size, float depth_buffer_thickness, uint eyeIndex, out float occlusion)
{
    occlusion = 1.f;

    // Reject hits outside the view frustum
    if ((hit.x < 0.0f) || (hit.y < 0.0f) || (hit.x > 1.0f) || (hit.y > 1.0f))
    {
        return 0.0f;
    }

    // Don't lookup radiance from the background.
    int2  texel_coords = int2(screen_size * hit.xy);  // (audit #7) render extent, no rescale
    // (audit #3) Validate against mip 0 -- the same level the traversal descends to
    // (HIZ_MIN_MIP == 0), and the true per-pixel depth.
    //
    // The 2x2 min of mip 1 that used to be read here measures the surface's *own* depth
    // gradient rather than the ray/surface separation the thickness test is about. A
    // clean intersection leaves the ray exactly on the depth plane of the texel it
    // stopped in, so against mip 0 it scores distance ~= 0 and confidence ~= 1; against
    // the 2x2 min of the neighbourhood it scores the gradient across that
    // neighbourhood, which on a grazing surface is ~9 game units at 1920 px / z = 1000 /
    // 80 deg incidence and rises with z and with the incidence angle -- more than the
    // former 5-15 unit thickness, i.e. confidence <= 0.1 over exactly the grazing ground
    // and terrain that fills most of a Skyrim frame.
    //
    // (The FidelityFX source this was ported from reads `texel_coords / 2, 1` because
    // there the traversal grid is half the depth hierarchy's resolution; here it is mip 0
    // itself.)
    //
    // Now unconditional: freewins applied it to the specular permutation only, because at
    // the time the diffuse look depended on the fallback path this starves. Unfreezing it
    // is the point of this change -- see F5 in the spec for the expected visual shift.
    float surface_z = SSRT_LoadDepth(texel_coords, 0);

    // (audit #6) Restored from the author's own fix in e59b35a75. Without it a ray that
    // stops on a background texel is validated against an equally-far surface depth,
    // yielding distance ~= 0 and confidence ~= 1 -- so sky/background colour is sampled
    // as a real hit, while GetNormalRoughness() below reads the cleared normal G-buffer
    // and turns the back-face test into a coin flip. The visible result is flickering
    // sky-coloured light leaks. The threshold stays a margin rather than an equality test
    // so a ray that stops one texel short of a sky silhouette is rejected too.
    static const float SKY_DEPTH_THRESHOLD = 1e-4;
#if SSRT_OPTION_INVERTED_DEPTH
    if (surface_z < SKY_DEPTH_THRESHOLD)
#else
    if (surface_z > (1.0 - SKY_DEPTH_THRESHOLD))
#endif
    {
        // Leaves occlusion at 1 (no occlusion), so the ray falls through to the cubemap
        // fallback unattenuated rather than being darkened.
        return 0;
    }

    float3 view_space_surface = SSRT_ScreenSpaceToViewSpace(float3(hit.xy, surface_z), eyeIndex);
    float3 view_space_hit     = SSRT_ScreenSpaceToViewSpace(hit, eyeIndex);
    float  distance           = length(view_space_surface - view_space_hit);

    // We accept all hits that are within a reasonable minimum distance below the surface.
    // Add constant in linear space to avoid growing of the reflections toward the reflected objects.
    float confidence = 1.0f - smoothstep(0.0f, depth_buffer_thickness, distance);
    confidence *= confidence;

    // We check if we hit the surface from the back, these should be rejected.
    float3 hit_normalVS;
    float hit_roughness;
    GetNormalRoughness(texel_coords, hit_normalVS, hit_roughness);
    float3 hit_normal = normalize(mul(FrameBuffer::CameraViewInverse[eyeIndex], float4(hit_normalVS, 0)).xyz);
    if (dot(hit_normal, world_space_ray_direction) > 0)
    {
        occlusion = 1 - confidence;
        return 0;
    }

    // Reject the hit if we didnt advance the ray significantly to avoid immediate self reflection
    //
    // (audit #5) This branch used to write `occlusion = 1 - confidence`, and a
    // self-intersection lands on the origin's own surface, so distance ~= 0, confidence
    // ~= 1, occlusion ~= 0 -- full occlusion. Downstream that is
    // `ao = lerp(1.0, occlusion, OcclusionStrength)` with OcclusionStrength defaulting to
    // 1.0, then `envColor *= MultiBounceAO(albedo, ao)`: the cubemap fallback gets
    // multiplied to black as well, so a failed ray does not merely miss, it darkens the
    // pixel. At DiffuseSPP = 2 half the samples self-intersecting halves the ambient.
    //
    // A ray that never left its own texel is a *failure to trace*, not evidence of an
    // occluder, so it must leave occlusion at the 1.0 the function entry establishes and
    // let the pixel fall through to the fallback unattenuated. Back-face hits above
    // remain the only occlusion source, which is the one case where the ray really did
    // run into geometry.
    //
    // This is also where the contact darkening the user currently likes came from: with
    // #4 fixed the branch fires far less often, and the hair/foliage darkening is
    // expected to come back through the legitimate path instead -- rays that now advance
    // properly, hit the hair, and return its dark screen radiance.
    float2 manhattan_dist = abs(hit.xy - uv);
    if ((manhattan_dist.x < (SSRT_SELF_HIT_TEXELS / screen_size.x)) && (manhattan_dist.y < (SSRT_SELF_HIT_TEXELS / screen_size.y)))
    {
        return 0;
    }

    // Fade out hits near the screen borders
    float2 fov      = 0.01 * float2(screen_size.y / screen_size.x, 1);
    float2 border   = smoothstep(float2(0.0f, 0.0f), fov, hit.xy) * (1 - smoothstep(float2(1.0f, 1.0f) - fov, float2(1.0f, 1.0f), hit.xy));
    float  vignette = border.x * border.y;

    return vignette * confidence;
}

#endif  // __SSRT_HIZ_RAYMARCH_HLSLI__
