// This file is rewritten from AMD's FidelityFX SDK.
//
// Copyright (C) 2024 Advanced Micro Devices, Inc.
// 
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files(the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and /or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions :
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.

#include "ScreenSpaceRayTracing/ssrt_common.hlsli"
#if defined(HR_ONE_RULE)
#include "Common/HistoryReproject.hlsli"  // (stage C) the one same-surface test

// (stage C) The RT gather's same-surface test (SSRT_RTFill neighbours, SSRT_RTGather): the one test (row kHRGather) in the HR_ONE_RULE build
// (History Reset: One Signal for All Effects on); the old arm keeps 53g's own expression (fxc reassociates the shared form differently in
// some permutations, so the old arm stays byte-identical only as written here; removed in D4).
#	define SSRT_GATHER_TOLERANCE(P) HR_Tolerance(length(P), 0.0, kHRGather)
#	define SSRT_GATHER_AGREE(PLANE, TOL, NQ, N) HR_Agree(PLANE, TOL, NQ, N, kHRGather)
#endif

// (batch 11, item A) REBLUR's front-end packing helpers, so that the ray march can write u0
// straight into the IN_*_RADIANCE_HITDIST layout NRD expects instead of handing a second
// full-screen pass the job of converting it. Header only -- it declares no registers and every
// symbol in it is prefixed _NRD_ / NRD_ / REBLUR_, so it cannot collide with anything
// ssrt_common.hlsli brings in.
#include "NRD/NRDReblurSH.hlsli"
#include "Common/OctNormal.hlsli"  // (A2) the one decoder per normal format (OctDecodeUnorm16, OctDecodeUnorm6)


Texture2D<float4> HistoryTexture : register(t0);
Texture2D<float4> MotionVectorTexture : register(t1);
Texture2D<float4> ScreenColorTextureMips : register(t3);
Texture2D<float> DepthTexture : register(t4);
Texture2D<float> DepthTextureMips : register(t5);
Texture2DArray<float> NoiseTexture : register(t6);
#if defined(DYNAMIC_CUBEMAPS)
TextureCube<float3> EnvTexture : register(t7);
TextureCube<float3> EnvReflectionsTexture : register(t8);
#   if defined(SSGI)
Texture2D<float> SsgiAoTexture : register(t9);
#   endif
#   if defined(SKYLIGHTING)
#	    include "Skylighting/Skylighting.hlsli"
Texture3D<sh2> SkylightingProbeArray : register(t10);
Texture2DArray<float3> stbn_vec3_2Dx1D_128x128x64 : register(t11);
#   endif
#endif
Texture2D<float3> AlbedoTexture : register(t12);

#if defined(DYNAMIC_CUBEMAPS) && defined(SSGI) && defined(SSRT_SPECULAR)
// (54o, feasibility 2026-12-19 eyes item 1) RT Specular Occlusion on the reflection's cubemap fallback. DeferredCompositeCS applies the
// RT bent-normal cone (RTSpecOcc.hlsli) to its own cubemap reflection, but wherever SSRT Specular owns a pixel its result replaces that
// value wholesale, and SSRT's miss fallback below only had the scalar Lagarde term. A low-roughness surface whose reflection points into
// an occluder the screen cannot see (an eye under its lids and brow) kept the full sky. Same data, same formula as the composite
// (t21 = Ray Tracing's blurred bent normal of this frame, b2 = its RTSpecOccCB, bound by DrawSSRTSpecular); RTSpecOccOn = 0 (switch
// "Reflection Misses: Occlusion" old, RT Specular Occlusion off, or no RTAO this frame: nothing is bound) leaves the old value exactly.
#	include "RayTracing/RTSpecOcc.hlsli"
Texture2D<unorm float4> RTSpecOccTexture : register(t21);
cbuffer RTSpecOccCB : register(b2)
{
	uint RTSpecOccOn;
	float RTSpecOccStrength;
	float2 RTSpecOccPad;
};
#	define SSRT_MISS_SPECOCC 1
#endif

// (contact noise) Deterministic near-field occlusion for the diffuse cubemap fallback.
//
// WHY THE VOTE IS SUPPRESSED IN THE NEAR FIELD. The fallback's near-field darkening used to come
// entirely from the per-ray `occlusion` term below, which is a two-sample Monte-Carlo vote on a hard
// sign test (see the long note at the application site). No reformulation of a 2-spp binary vote can
// be quiet: estimating a smooth visibility field from two samples carries a +-0.5 quantisation error
// by construction, and on this path nothing downstream removes it -- the SVGF chain's edge stops
// collapse at exactly the depth and normal discontinuities a contact region is made of, and the user
// may have no anti-aliasing at all. The only fix is to stop estimating that field stochastically, so
// the vote hands the near field to a deterministic kernel instead.
//
// WHERE THAT KERNEL IS NOW. In Screen Space GI. This file used to include
// EnvironmentAmbient/EnvAmbient.hlsli and evaluate a ten-tap contact kernel itself, once per pixel,
// with a frame-static spiral and an LDS broadcast across the z slices -- one of three independent,
// unfiltered evaluations of the same signal in the pipeline. SSGI now runs it once per frame at full
// resolution with its own temporal accumulator and folds the result into the AO channel this file
// already reads (`ao *= 1 - SsgiAoTexture` at the application site), so the darkening arrives here
// with no code of its own, denoised, and identical to what every other consumer sees.
//
// The dependency on eatures/Environment Ambient/ went with it: that folder is non-CORE, so this
// file used to compile the whole change out on an SSRT-without-L1 install. It now needs only SSGI's
// own AO texture, which it was reading anyway.

// UAV register map (audit P6 / #20). Must stay in lockstep with the `uavs` arrays in
// ScreenSpaceRayTracing::DrawSSRTDiffuse / DrawSSRTSpecular:
//   u0                       radiance + confidence output       (all permutations)
//   u1     SSRT_SPECULAR     specular hit distance -> texHitDistance, consumed by
//                            Upscaling.cpp as the DLSS-RR specular guide
//   u1..u4 SHARC_*           hash entries / copy offsets / voxel data / voxel prev
//   u5     diffuse           raw hit confidence -> texSSRTDiffuseConfidence
// SSRT_SPECULAR and the SHARC permutations are mutually exclusive (SHARC only exists on
// the diffuse path), so both may claim u1.
// The former u1, SSRPDFOutput -> texHitPDF, had no consumer anywhere in the pipeline
// and is gone. That also resolves the old u2 double declaration in the specular
// permutation (SSRTHitDistanceOutput plus u_SharcHashEntriesBuffer), which only
// compiled because fxc strips the unused one.
RWTexture2D<float4> SSRColorOutput : register(u0);

#if defined(SSRT_SPECULAR)
RWTexture2D<float> SSRTHitDistanceOutput : register(u1);
#endif

// (ambient reinjection) A second, deliberately denoiser-independent home for the diffuse hit
// confidence.
//
// .w of SSRColorOutput carries the same number, but only until the SVGF chain runs: with
// EnableSVGF on, ssrt_temporal.hlsl overwrites .w with the luminance variance and the
// variance / a-trous passes keep it there, because that is the channel the edge-stopping
// function is steered by. The composite-side ambient reinjection needs the confidence *after*
// the denoiser has run, so it cannot read .w and cannot be threaded through four ping-ponging
// passes without colliding with the quantity they exist to compute.
//
// A dedicated R8_UNORM surface costs one byte per render texel (~8 MB of a 4K allocation
// against ~33 MB for each of the eight full-screen RGBA16F surfaces this feature already
// holds) and its 1/255 quantisation is an order of magnitude below the residual noise of the
// spatial smoothing this value gets in ssrt_diffuse_composite.hlsl. Being UNORM also means a
// read is a [0,1] value by construction, so no consumer needs its own finiteness test.
#if !defined(SSRT_SPECULAR)
RWTexture2D<float> SSRTConfidenceOutput : register(u5);

// (batch 1, item 2) The diffuse per-pixel hit distance, encoded as a correlation length in
// texels, reciprocally encoded as t / (t + SSRT_HITT_REF_TEXELS) -- see that constant in
// ssrt_common.hlsli.
// Read by the diffuse permutation of ssrt_spatial.hlsl to size its kernel per pixel.
//
// A slot of its own rather than a channel of an existing surface, for the reasons the audit
// already established for the confidence pair:
//   * .w of SSRColorOutput carries the confidence until the SVGF chain runs, and from
//     ssrt_temporal.hlsl onwards it carries the luminance variance -- the one channel the whole
//     a-trous edge-stop is steered by. There is no third meaning available there.
//   * texSSRTDiffuseConfidence is R8_UNORM and full. Widening it to R8G8 would cost the same
//     two bytes per texel as a second R8 surface while entangling the denoiser's kernel sizing
//     with the ambient-reinjection path that DeferredCompositeCS reads, so the surfaces stay
//     separate.
// u6, because u1..u4 belong to the SHARC buffers on the permutation that has them and u5 to the
// confidence. Seven UAVs, against the eight a cs_5_0 dispatch may bind.
RWTexture2D<float> SSRTDiffuseHitDistanceOutput : register(u6);
#endif


cbuffer SSRTCB : register(b1)
{
    uint MaxSteps;
    uint MaxMips;
    uint UseDynamicCubemapsAsFallback;
    float Thickness;
    float NormalBias;
    float BRDFBias;
    float OcclusionStrength;
    float CubemapNormalization;
    // --- row 2 ---
    // (diagnostic T2) Non-zero freezes the per-frame phase of the ray-direction noise; see
    // SampleRandomVector2DBaked.
    uint FreezeNoisePhase;
    // (S3.10) Non-zero takes the sample scramble from the baked blue-noise array at t6; zero
    // takes it from a pcg3d hash, which is what shipped before. See SampleRandomVector2DBaked.
    uint UseBlueNoise;
    // (batch 8) Declared only so that CubemapFillBlend lands on its real offset. Row 2 of
    // ScreenSpaceRayTracing::SSRTCB is full, HLSL has no syntax for skipping a constant-buffer
    // slot, and this file reads neither of these two -- ssrt_diffuse_composite.hlsl is their
    // consumer. Naming them rather than declaring a `uint2` pad keeps the mirror readable and
    // greppable; fxc strips unreferenced cbuffer members from the binding either way.
    uint TemporalAmbientConfidence;
    float AmbientConfidenceInvMaxFrames;
    // --- row 3 ---
    // (batch 8) beta: the fraction of the hemisphere the rays could *not* resolve that is filled
    // from the dynamic cubemap instead of from the vanilla ambient DeferredCompositeCS re-adds.
    //
    // The composite needs no knowledge of this at all. It computes
    // `ambientKeep = 1 - conf * strength` from the confidence this file reports, so folding the
    // fill into the reported (radiance, confidence) pair makes the composite's own subtraction
    // balance the books automatically -- see the derivation at the application site.
    //
    // 0 is the pure ambient-reinjection behaviour and every expression this value appears in
    // folds away at that value, which is what makes the default bit-identical. 1 fills the whole
    // unresolved fraction from the cubemap, i.e. arithmetically the legacy fallback, but reached
    // through the composite's subtraction rather than by zeroing the forward ambient.
    //
    // Only ever non-zero while SharedData::ssrtSettings.AmbientReinjection is set and the diffuse
    // cubemap fallback has a cubemap to sample: DrawSSRTDiffuse zeroes it in every other case, and
    // DrawSSRTSpecular passes 0 unconditionally. So neither the fallback path nor the specular
    // permutation needs a guard of its own.
    float CubemapFillBlend;
    // (batch 11, item A) REBLUR's hit-distance normalization constants. The same three values
    // the C++ side hands nrd::ReblurSettings::hitDistanceParameters -- REBLUR denormalizes with
    // them internally, so the producer and the denoiser must agree. They used to live in a
    // constant buffer of their own (NRDPackCB, read by ssrt_nrd_pack.hlsl); that shader is gone
    // and these took the three pad slots row 3 already had, so the buffer did not grow for them.
    float NRDHitDistA;
    float NRDHitDistB;
    float NRDHitDistC;
    // --- row 4 ---
    // (batch 11, item A) Non-zero makes the output block below write u0 in REBLUR's front-end
    // layout (YCoCg radiance + normalized hit distance) instead of the chain's own linear
    // radiance layout -- and the C++ side binds texNRDPackInput at u0 in exactly that case. Zero
    // is the pre-existing behaviour, bit for bit: every expression the flag gates is skipped.
    //
    // Set only when DrawSSRT{Diffuse,Specular} has already resolved this frame's effective
    // denoiser to REBLUR, which is the same condition that calls RunReblur.
    uint NRDFrontEndPack;
    // (batch 28) Roughness above which the specular march is skipped entirely. Takes one of the
    // three spare floats row 4 already had, so SSRTCB does not grow. Read only under
    // SSRT_SPECULAR; the diffuse permutation declares it to keep one shared layout.
    float SpecularMaxRoughness;
    // (batch 36f) Distance limit, in NRD viewZ units (game units). DistanceCapEnd == 0 is "off"
    // and every expression below that reads these is behind that test. Otherwise a pixel whose
    // viewZ is at or past DistanceCapEnd is not traced (the same "no ray" path a sky pixel takes:
    // radiance 0, confidence 0), and on the diffuse chain the result fades to zero between
    // DistanceCapStart and DistanceCapEnd. The two take row 4's last two spare floats, so the
    // buffer does not grow.
    float DistanceCapStart;
    float DistanceCapEnd;
#if defined(SSRT_RT_REFLECT) && defined(SSRT_SPECULAR) && defined(DYNAMIC_CUBEMAPS)
    // --- row 5 --- (48d) RT reflections gap fill; only the SSRT_RT_REFLECT permutation declares these two rows (every other
    // permutation keeps declaring the five-row prefix, so its code is unchanged).
    uint RTFlags;             // kRTFill* bits
    float RTMatchRelative;    // cubemap position check: tolerance share of the hit's camera distance
    float RTMatchMin;         // ... plus this many units
    float RTShadeScale;       // (48g) "Off-screen Hit Brightness" (the material colour of off-screen hits, kRTFillMaterial)
    // --- row 6 ---
    float4 RTCaptureOffset;   // xyz: this frame's camera minus the camera of the last plain cubemap capture (units); w 1 = known
    // --- row 7 --- (53f) the roughness ramp of the RT weight (1 - smoothstep(start, end, r); "Full Roughness Range" sends 2 / 3) and the
    // band resolve.
    float RTRoughStart;
    float RTRoughEnd;
    uint RTResolve;           // kRTResolve* bits
    uint RTNaIdentity;        // (U1-3) (F2-D) 1 = Ray Tracing's surface identity texture (t28) was written this frame (RayTracing::BindNaSurfId)
#endif
};

// (48d) RT reflections gap fill (SSRT_RT_REFLECT, specular only, needs Dynamic Cubemaps). Where SSR finds nothing (the cubemap fallback
// branch below), this frame's reflection ray of the pixel (Ray Tracing's TraceReflectCS: hit type / confidence / distance + direction)
// replaces the cubemap guess by a weight w (its confidence x the direction check):
//   miss                -> the cubemap with sky (the sky really is visible in that direction), without the skylighting occlusion guess;
//   hit, on screen      -> the screen colour at the projected hit (its depth matches), like an SSR hit;
//   hit, off screen     -> the dynamic cubemap in the direction of the hit point from the cubemap's capture position: its raw colour
//                          where the cubemap's stored position matches the hit, else the cubemap without sky (no sky term);
//   nothing in a rough ray's shortened range, not traced, w 0 -> the old path exactly.
// The permutation is used only on frames with a valid record (RayTracing::AcquireReflectionGapFill); otherwise the plain permutation runs.
#if defined(SSRT_RT_REFLECT) && defined(SSRT_SPECULAR) && defined(DYNAMIC_CUBEMAPS)
#   define SSRT_RT_FILL 1
Texture2D<uint> RTReflectHit : register(t13);           // word 0: bit 7 traced, bits 0-2 type, 3-5 confidence, 16-31 distance (f16)
Texture2D<uint> RTReflectDir : register(t14);           // word 1: octahedral direction, 16 + 16 bits
TextureCube<float4> RTCubemapPosition : register(t15);  // Dynamic Cubemaps: the plain capture's stored positions (x 0.001 units)
TextureCube<float4> RTCubemapRaw : register(t16);       // ... and its raw colours
RWTexture2D<unorm float4> RTUseDebug : register(u2);    // "RT Reflection Use" (Ray Tracing's debug colour; written only with kRTFillDebug)
static const uint kRTFillDebug = 1u, kRTFillBeyond = 2u, kRTFillLobe = 4u, kRTFillMatch = 8u, kRTFillHitDistance = 16u, kRTFillWarmUp = 32u;
static const uint kRTFillMaterial = 64u;  // (48g) "Off-screen Hit Color: Material": RTShade holds the hit's own shaded colour
static const uint kRTFillPreferBright = 128u;  // (48h) "Off-screen: Prefer Brighter Cubemap" (only with kRTFillMaterial)
// (53k) "Trace Only Where the Screen Missed": the march marks u7 (cleared to 0 by the CPU) where its own screen hit was not confident
// (confidence < 0.9) on a pixel the RT weight can reach (roughness < RTRoughEnd); next frame's reflection prep traces only near such pixels.
static const uint kRTFillMissMask = 256u;
RWTexture2D<uint> RTMissMask : register(u7);
// (53o) "Use Remembered Screen Colour" (land): where the cubemap's stored position matches the hit (match from 0.4, full at 0.6) and the
// stored texel can be trusted (53h Clean Edges' rules: geometry share, convergence, no silhouette next to sky, not isolated), the colour
// the screen showed there when it was captured wins over the shaded material colour (RTShade). Off: 53n.
static const uint kRTFillRemember = 512u;
// (53p) Mirrors (RT Reflections mode Mirrors): kRTFillMirrorOwn -- below RTRoughStart the RT colour owns the pixel (it replaces SSR's hit too, by the
// ray's weight; the ramp to RTRoughEnd fades it out), and a fully owned pixel whose own mirror ray traced skips the screen march. kRTFillStrict --
// the on-screen colour test is one-sided (hidden when the scene is in front of the hit by 4 u + 0.5 %, smooth to 2x; behind it the 16 u + 3 %
// window) and the screen border band is 5 %. "Smooth Surfaces: Screen First (old)" sends neither: the 53o gap fill with the mirror ramp.
static const uint kRTFillMirrorOwn = 1024u, kRTFillStrict = 2048u;
Texture2D<float4> RTShade : register(t18);  // (48g) ReflectShadeCS: rgb linear colour, a = how much of it to use (0 = no material data)
static const uint kRTResolveOn = 1u;        // (53f) "Band Resolve": the band's pixels from this frame's traced neighbours (ray reuse)
static const uint kRTRecordWater = 0x400u;  // (53f) a water mirror ray (the water SSR pass reads it, never the land)
// (53h) RTResolve bits: "Firefly Clamp", "RT Smoothing" (the march reads ssrt_rt_smooth.hlsl's result at t19 / t20), "Stable Hit
// Distance for NRD", and (pass B only) "the history at t21 / t22 belongs to the previous frame at this size".
static const uint kRTResolveFirefly = 2u, kRTResolveSmooth = 4u, kRTResolveStableDist = 8u, kRTResolveHistory = 16u;
static const float kRTFireflyRatio = 4.0;
// (53h) RT Smoothing's result (the march; pass B reads pass A's here): rgb the RT colour (as SSRT_RTFill's), a its weight; aux .x =
// f16 mean hit distance (bits 0-15, -1 = no hit) | unorm16 the stable normalised hit distance for REBLUR (bits 16-31).
Texture2D<float4> RTSmoothColor : register(t19);
Texture2D<uint4> RTSmoothAux : register(t20);
// (U1-3) A pixel WITHOUT AN ANSWER (Ray Tracing's TraceReflectCS: record 0x40, bit 7 clear -- its receiving surface could not be told, nothing
// was traced from it) is a missing sample: it is never a donor (not traced), and the band resolve fills it only from traced neighbours on its
// surface: package/Shaders/Common/NoAnswerFill.hlsli's test, here (2) (F2-D) the same surface identity (Ray Tracing's identity texture at t28,
// this frame's, the record's own pixel grid) on top of the gather's own same-surface gates (plane distance kHRGather, normal, roughness: (3)). Band Resolve
// off, or no such neighbour: no RT colour (SSR + cubemap). Counted (NoAnswerFill.hlsli kNaWordReflect*) in Ray Tracing's no-answer counter
// (u5; null = not counted) where the resolve decides: RT Smoothing's pass A, else the march.
#   include "Common/HistoryReproject.hlsli"  // NoAnswerFill.hlsli's includer rule (also without HR_ONE_RULE)
#   define NA_SURF_ID_REGISTER t28  // (F2-D) NoAnswerFill.hlsli NaSurfId
#   include "Common/NoAnswerFill.hlsli"
Texture2D<float> RTDepthMask : register(t23);
RWByteAddressBuffer RTNaCounter : register(u5);
bool SSRT_RTNoAnswer(uint2 a_pixel)
{
    return (RTReflectHit[a_pixel] & 0xC0u) == 0x40u;
}
uint SSRT_RTIdentity(uint2 a_pixel)
{
    return NaIdentityAt(int2(a_pixel), RTNaIdentity != 0u);  // (F2-D)
}
void SSRT_RTNaCount(bool a_filled)
{
    uint previous;
    RTNaCounter.InterlockedAdd((a_filled ? kNaWordReflectFilled : kNaWordReflectFallback) * 4u, 1u, previous);
}
#else
#   define SSRT_RT_FILL 0
#endif

// (audit #21) Never defined by ScreenSpaceRayTracing::CompileComputeShaders, so this is
// always 0 in every shipped permutation: the engine depth buffer is not inverted (see
// SSRT_IS_FAR_PLANE in ssrt_common.hlsli). The guarded branches are kept only so the
// option remains available, and are unified on this single spelling -- one of them used
// to be `#ifdef SSRT_INVERTED_DEPTH_RANGE`, which never matched and therefore hid
// non-compiling code.
#define SSRT_OPTION_INVERTED_DEPTH 0

#define HIZ_MAX_ITERATIONS MaxSteps
// (batch 12) The traversal's finest level *is* the resolution the pass traces at.
//
// Under SSRT_SPARSE_HALFRES that is mip 1 of the Hi-Z pyramid, which is natively half sized:
// with `screen_size` the render extent, SSRT_GetMipResolution(screen_size, 1) is exactly the
// compact grid, so cell boundaries keep lining up with texel boundaries and MaxSteps keeps its
// reach in screen terms. Starting at mip 0 there would make the ray re-test every texel twice.
//
// Under SSRT_SPARSE_CHECKERBOARD it stays 0, and that is not an oversight: a checkerboard
// sample *is* a full-resolution pixel, so its ray is the same ray the full-resolution pass
// would trace for that pixel and it must walk the same cell grid. The consequence is that
// checkerboard rays are individually more expensive than half-resolution ones even though both
// modes trace the same number of them.
#if defined(SSRT_SPARSE_HALFRES)
#   define HIZ_MIN_MIP 1
#else
#   define HIZ_MIN_MIP 0
#endif
// (batch 12) The self-intersection radius in SSRT_ValidateHit, in full-resolution texels --
// `screen_size` is a full-resolution extent, so the number has to be expressed in those. It is
// "two texels of the traversal grid", and under SSRT_SPARSE_HALFRES one grid texel is two
// full-resolution texels. Spelled as a macro rather than a static const so the default path is
// textually the literal it always was.
#if defined(SSRT_SPARSE_HALFRES)
#   define SSRT_SELF_HIT_TEXELS 4.f
#else
#   define SSRT_SELF_HIT_TEXELS 2.f
#endif
#define SSRT_FLOAT_MAX 3.402823466e+38
#define SSRT_DEPTH_HIERARCHY_MAX_MIP MaxMips
#if defined(SSRT_SPECULAR)
#   define SAMPLES_PER_PIXEL 1
#else
#   define SAMPLES_PER_PIXEL DIFFUSE_SPP
#endif

// (audit #7 / #17) `screen_size` is the *render* extent, on both permutations.
//
// Two conventions used to coexist here, gated on SSRT_SPECULAR through a
// SSRT_DEPTH_COORD_SCALE macro:
//
//  * legacy (diffuse): `screen_size` was the full buffer extent, so cell boundaries were
//    computed on a 1/fullDim grid while every depth fetch rescaled its coordinate by
//    DynamicResolutionParams1.xy to land inside the pyramid's dynamic-resolution
//    sub-rect. Under DRS with ratio s < 1 (DLSS Quality s ~= 0.667) a cell is s times
//    smaller than a texel: the ray re-tests the same texel 1/s times, the effective reach
//    of MaxSteps shrinks by s, and the tile/mip decisions stop lining up with texel
//    boundaries -- so the mip pyramid, whose whole purpose is to skip empty space a tile
//    at a time, is stepping through fractions of single texels.
//
//  * render resolution (specular, from freewins): `screen_size` is the render extent, so
//    the traversal grid coincides with the pyramid's valid area at every mip
//    (valid extent of mip m == renderDim >> m) and no rescale is needed anywhere.
//
// Only the second is coherent, and it is now the only one. The macro and its gate are
// gone, and diffuse and specular walk the same cell grid.
//
// It also settles audit #17, which flags two lengths in SSRT_ValidateHit as
// resolution-dependent. Only one of them is:
//
//  * the self-intersection radius `2 / screen_size` is a texel count in the same [0,1]
//    render-normalised uv space as `hit.xy`, so on the full extent it measured 2s ~= 1.33
//    render texels rather than 2. Unifying the convention makes it mean what it says.
//  * the border vignette's `fov = 0.01 * float2(screen_size.y / screen_size.x, 1)` is
//    *not* affected: DRS scales both extents by the same ratio, so the quotient -- and
//    with it the vignette band in uv -- is identical under either convention. Nothing to
//    fix, and nothing changes.

// (52f) ProjectPosition .. SSRT_ValidateHit live in Common/SSRTHiZRaymarch.hlsli (shared with the water reflection tracer).
#include "Common/SSRTHiZRaymarch.hlsli"
#if defined(SSRT_SPECULAR)
#   include "Common/ReflectionOwner.hlsli"
// (53p) "Reflection Owner" (Ray Tracing debug view): the owner mix of each pixel's reflection (Common/ReflectionOwner.hlsli palette, alpha 1 =
// written). Bound only while the view is shown; otherwise u3 is null and the store is discarded.
#   if !defined(SSRT_RT_SMOOTH)  // ssrt_rt_smooth.hlsl uses u3 itself (and never this file's main)
RWTexture2D<unorm float4> ReflectOwner : register(u3);
#   endif
float3 SSRT_OwnerOfUse(uint a_use)
{
    // SSRT_RTFill's use codes: 1 screen, 2 cubemap matched, 3 cubemap without sky, 4 sky, 5 material, 6 RT Smoothing (its mix: shaded), 7 remembered.
    return a_use == 1u ? ReflectionOwner::kRTScreen : (a_use == 2u ? ReflectionOwner::kCubeMatched : (a_use == 4u ? ReflectionOwner::kEngineSky :
           (a_use == 5u || a_use == 6u ? ReflectionOwner::kRTShaded : (a_use == 7u ? ReflectionOwner::kRTRemembered : ReflectionOwner::kCube))));
}
#endif

bool IsMirrorReflection(float roughness)
{
    return roughness < 0.1;
}

float3 Sample_GGX_VNDF_Ellipsoid(float3 Ve, float alpha_x, float alpha_y, float U1, float U2) { return SampleGGXVNDF(Ve, alpha_x, alpha_y, U1, U2); }

float3 Sample_GGX_VNDF_Hemisphere(float3 Ve, float alpha, float U1, float U2) { return Sample_GGX_VNDF_Ellipsoid(Ve, alpha, alpha, U1, U2); }

float3x3 CreateTBN(float3 N) {
    float3 U;
    if (abs(N.z) > 0.0) {
        float k = sqrt(N.y * N.y + N.z * N.z);
        U.x     = 0.0;
        U.y     = -N.z / k;
        U.z     = N.y / k;
    } else {
        float k = sqrt(N.x * N.x + N.y * N.y);
        U.x     = N.y / k;
        U.y     = -N.x / k;
        U.z     = 0.0;
    }

    float3x3 TBN;
    TBN[0] = U;
    TBN[1] = cross(N, U);
    TBN[2] = N;
    return transpose(TBN);
}

#define GOLDEN_RATIO 1.61803398875f

// (S3.10) NUMBER OF ARRAY SLICES IN noise.dds. Read out of the file's own DX10 header, not
// assumed: dxgiFormat 80 (BC4_UNORM), 128x128, 8 mips, arraySize 64. That figure matters
// because the blue-noise path this constant serves was previously written -- and commented out
// -- as `NoiseTexture[uint3(coord, 0)]` paired with `NoiseTexture[uint3(coord, 64)]`, and slice
// 64 does not exist in a 64-slice array. An out-of-range Load returns 0, so the y coordinate of
// every sample would have been a constant and the second dimension of the hemisphere sample a
// pure spatial ramp. That is almost certainly why the path was abandoned rather than debugged.
#define SSRT_NOISE_SLICE_MASK 63u

// (S3.10) Second tap offset for the y coordinate.
//
// noise.dds is a *scalar* blue-noise array, so a 2D sample needs two values. Taking them from
// two positions within the same slice is the standard construction: a blue-noise field's
// autocorrelation is negligible beyond a few texels, so two taps this far apart are effectively
// independent while each remains blue-noise distributed *across the screen*, which is the
// property that buys the perceptual win. Coprime with 128 in both axes so the pairing does not
// degenerate on any lattice the tiling can produce.
#define SSRT_NOISE_TAP2_OFFSET uint2(61, 37)

float2 SampleRandomVector2DBaked(uint2 pixel, uint index, uint numSamples) {
    // (diagnostic T2) The frame counter is the *only* thing that makes this pixel's sample
    // directions differ from frame to frame, so replacing it with a constant turns the 2-spp
    // Monte-Carlo estimate into a fixed, screen-space-locked pattern. That is precisely the
    // discriminator the audit needs: smearing caused by an upscaler clamping a *changing*
    // stochastic signal along motion must vanish, while smearing caused by the SVGF temporal
    // pass's own reprojection must be unaffected. Diagnostic only -- frozen noise is noise a
    // denoiser cannot average away.
    const uint noisePhase = FreezeNoisePhase != 0 ? 0u : SharedData::FrameCount;

    // (S3.10) The scramble Hammersley16 is given: blue noise by default, hash white noise as
    // the A/B alternative.
    //
    // WHY THIS IS THE RIGHT SEAM. Hammersley16 uses its argument as a per-pixel Cranley-Patterson
    // shift on the first coordinate and an XOR scramble on the second, so the argument decides
    // *where in the sequence* each pixel starts while the sequence itself keeps the intra-pixel
    // stratification of the N samples. Replacing the whole function with a raw texture fetch --
    // which is what the commented-out code did -- would have thrown that stratification away and
    // handed every one of a pixel's N samples the same direction. Only the scramble changes here.
    //
    // WHAT IT BUYS. The error of a 2-spp estimate does not get smaller; it gets *rearranged*.
    // A hash gives neighbouring pixels independent scrambles, so the error field is white --
    // energy spread evenly across all spatial frequencies, including the low ones that read as
    // blotching and that no small denoiser kernel and no upscaler can remove. A blue-noise
    // scramble pushes that energy into the high frequencies, where every subsequent stage --
    // the a-trous kernel, REBLUR's spatial pass, the upscaler, and the eye's own contrast
    // sensitivity falloff -- attenuates it. Same samples, same cost (one or two texture taps
    // against two pcg3d hashes, which is a wash), materially quieter picture.
    //
    // WHY THE PHASE STILL ADVANCES PER FRAME. The third axis of this array is the temporal one,
    // so the slice index carries the per-frame phase. Freezing it would give a fixed screen-space
    // pattern -- which is exactly what the T2 diagnostic is for and exactly what REBLUR's
    // temporal accumulation must not be handed, because it averages over frames and can only
    // average away something that changes.
    uint2 xi;
    if (UseBlueNoise != 0) {
        const uint2 coord = uint2(pixel.x & 127u, pixel.y & 127u);
        const uint2 coord2 = (coord + SSRT_NOISE_TAP2_OFFSET) & 127u;
        // One slice per (frame, sample) pair, so the N samples of a frame are decorrelated from
        // each other as well as from the previous frame's.
        const uint slice = (noisePhase * numSamples + index) & SSRT_NOISE_SLICE_MASK;
        // BC4 carries 8 bits, so the fetch quantises to 1/255 and is shifted into the high byte
        // of the 16-bit scramble Hammersley16 expects. The low byte being zero costs nothing
        // that matters: it makes the per-pixel shift a multiple of 1/256, an order of magnitude
        // finer than the angular resolution a 2-spp hemisphere estimate can resolve.
        const uint nx = (uint)(NoiseTexture[uint3(coord, slice)] * 255.0f + 0.5f);
        const uint ny = (uint)(NoiseTexture[uint3(coord2, slice)] * 255.0f + 0.5f);
        xi = uint2(nx, ny) << 8u;
    } else {
        int3 seed = int3(pixel.xy, 0);
        seed.z = Random::pcg3d(int3(seed.xy, noisePhase)).x;
        xi = Random::pcg3d(seed).xy / 0x10000;
    }
    float2 E = Hammersley16(index, numSamples, xi);
#if defined(SSRT_SPECULAR)
    E.y = lerp(E.y, 0, BRDFBias);
#endif
    return E;
}

float3 SampleReflectionVector(float3 view_direction, float3 normal, float roughness, int2 dispatch_thread_id, uint index, uint numSamples, out float pdf) {
    if (roughness < 0.001f) {
        pdf = 1.0f;
        return reflect(view_direction, normal);
    }
    float3x3 tbn_transform = CreateTBN(normal);
    float3   view_direction_tbn = mul(-view_direction, tbn_transform);
    float2   u = SampleRandomVector2DBaked(dispatch_thread_id, index, numSamples);
    // float3   sampled_normal_tbn = Sample_GGX_VNDF_Hemisphere(view_direction_tbn, roughness, u.x, u.y);
#if defined(SSRT_SPECULAR)
    float4   sampled_normal_tbn = ImportanceSampleGGX(u, roughness * roughness * roughness * roughness);
#else
    float4   sampled_normal_tbn = CosineSampleHemisphereConcentric(u);
#endif
#ifdef PERFECT_REFLECTIONS
    sampled_normal_tbn.xyz = float3(0, 0, 1); // Overwrite normal sample to produce perfect reflection.
#endif
#if defined(SSRT_SPECULAR)
    float3 reflected_direction_tbn = reflect(-view_direction_tbn, sampled_normal_tbn.xyz);
#else
    float3 reflected_direction_tbn = sampled_normal_tbn.xyz;
#endif
    // Transform reflected_direction back to the initial space.
    float3x3 inv_tbn_transform = transpose(tbn_transform);
    pdf = sampled_normal_tbn.w;
    return mul(reflected_direction_tbn, inv_tbn_transform);
}

float3 ScreenSpaceToWorldSpace(float3 screen_space_position, float4x4 invViewProj)
{
    return InvProjectPosition(screen_space_position, invViewProj);
}

float3 ScreenSpaceToViewSpace(float3 screen_uv_coord, float4x4 invProj)
{
    return InvProjectPosition(screen_uv_coord, invProj);
}

// (audit P4) `samples` only ever needs to be shared when several rays per pixel are
// spread across the thread group's z slices and thread z == 0 sums them up. The
// specular permutation and the SHARC update pass both run one sample per pixel, so
// there the whole LDS round trip -- and the group-wide barrier that goes with it --
// is pure overhead; they use a plain local instead.
#if defined(SSRT_SPECULAR)
#   define SSRT_USE_SAMPLE_LDS 0
#else
#   define SSRT_USE_SAMPLE_LDS 1
#endif

#if SSRT_USE_SAMPLE_LDS
// (audit P4) Index as y * 8 + x, not x * 8 + y. LDS is banked on consecutive dwords,
// so with x * 8 + y the eight threads of a row (fixed y, x = 0..7) land 8 * sizeof(float4)
// = 32 dwords apart and collide on the same bank, serialising the access eight ways.
// y * 8 + x makes a row contiguous. This is a pure bijective remap of the slots --
// every thread still owns exactly one slot and the z == 0 reduction reads the same
// slots it did before -- so it is bit-for-bit output preserving.
groupshared float4 samples[64][SAMPLES_PER_PIXEL];
#   define SSRT_SAMPLE_SLOT (groupThreadID.y * 8 + groupThreadID.x)
// (batch 1, item 2) The per-sample encoded hit distance, resolved by the same z == 0 lane and
// across the same barrier as `samples`. Same y * 8 + x slot mapping for the same LDS banking
// reason; at one dword per slot the eight threads of a row are contiguous.
//
// A parallel array rather than a fifth channel because `samples` is a float4 with all four
// channels spoken for (rgb radiance plus the confidence the resolve also has to average).
// 4 bytes per lane per sample: 512 bytes at the default DiffuseSPP 2, 4096 at the slider's
// maximum of 16, on top of the 2048 / 16384 `samples` already costs.
groupshared float hitNorms[64][SAMPLES_PER_PIXEL];
#endif

// (audit P4 / #10) `groupshared float4 weights[64][SAMPLES_PER_PIXEL]` and the
// LocalBRDF() that fed it are gone: nothing ever read the array back, so the specular
// path never actually applied any BRDF/pdf weighting, and the write cost half of the
// group's LDS budget (hurting occupancy) for nothing. Deleting it also retires the
// swapped L/N arguments at the single call site (audit #10) permanently. Reintroducing
// BRDF weighting is a separate, look-changing piece of work.


// (guard G2) Last gate before the radiance leaves the ray march and becomes the input of
// the SVGF chain, whose history textures are persistent and -- until G8 -- never cleared.
// Every path that can produce a non-finite value converges here: the kMAIN sample (G1
// covers the read itself, this covers the arithmetic applied after it), the cubemap
// fallback's normalisation ratio (G7), the skylighting product, and the per-SPP average
// below. Sanitising once at the write is cheaper than auditing each contributor and is
// what makes "one bad frame" recoverable instead of permanent.
//
// The clamp is on the colour channels only. .w is confidence (diffuse) or confidence
// (specular) and is a [0,1] quantity; filterNaN/filterInf are the whole guard it needs.
//
// No-op on healthy data: filterNaN is the identity on any ordered float, filterInf the
// identity on any value below infinity, and min(x, 128) the identity for the entire
// legitimate radiance range (see SSRT_MAX_RADIANCE). Bit-exact, not merely close.
float4 SSRT_SanitiseRadianceOutput(float4 color)
{
    color = filterNaN(color);
    color = filterInf(color);
    color.rgb = min(color.rgb, SSRT_MAX_RADIANCE);
    return color;
}

// ============================================================================================
// (batch 11, item A) REBLUR front-end packing, folded in from the retired ssrt_nrd_pack.hlsl.
//
// WHY THE STORAGE ROUND TRIPS ARE REPRODUCED EXPLICITLY. The pack pass read its inputs back
// out of textures the ray march had just written: the radiance out of an R16G16B16A16_FLOAT
// surface, the diffuse hit-distance encoding out of an R8_UNORM one. Computing the same
// quantities from the full-precision locals instead would produce a *different* (in fact
// slightly better) number, and "slightly better" is not what this change is for -- the point is
// to delete two full-screen passes at no visual cost whatsoever. So the two conversions are
// applied by hand, which makes the arithmetic below bit-identical to what the pack pass
// computed and keeps the burden of proof on arithmetic rather than on perception.
//
// Both conversions are exactly specified, which is what makes this work at all:
//   * FLOAT -> FLOAT16 is IEEE half with round-to-nearest-even, and the f32tof16 / f16tof32
//     intrinsic pair is that same conversion.
//   * FLOAT -> UNORM8 is round-to-nearest-even of clamp(x, 0, 1) * 255, and HLSL's round()
//     compiles to DXBC round_ne -- nearest *even*, not C's ties-away-from-zero.
//
// (batch 36f) SSRT_Fp16RoundTrip3 and SSRT_NRDViewZ now live in ssrt_common.hlsli, unchanged, so
// the diffuse composite can use the same two functions (folded unpack, distance limit).
float SSRT_Unorm8RoundTrip(float v)
{
    return round(saturate(v) * 255.0f) / 255.0f;
}

float3 SSRT_NRDHitDistParams()
{
    return float3(NRDHitDistA, NRDHitDistB, NRDHitDistC);
}

// (guard G7) Non-finite guard on the CubemapNormalization brightness ratio.
//
// The ratio is directionalAmbientLuminance / max(envLuminance, 1e-4); a non-finite
// DirectionalAmbient produces Inf, at which point the surrounding
// `lerp(envColor, envColor * ratio, CubemapNormalization)` is *worse* than a plain
// multiply, because at the default CubemapNormalization = 0 the lerp evaluates
// envColor + 0 * (Inf - envColor) = 0 * Inf = NaN. The feature being switched off does not
// protect it.
//
// Deliberately NOT a magnitude ceiling. The numerator (DALC luminance scaled by
// ReflectionNormalisationScale) and the denominator (the cubemap's mip-15 average
// luminance) are not comparable quantities -- bridging that scale gap is the entire job of
// CubemapNormalization -- and in regions with no direct light the honest ratio routinely
// runs far past any small constant. A first version of this guard capped the ratio at 16
// and measurably darkened the fallback in exactly those regions. Magnitude overflow is
// already contained downstream by G2's SSRT_MAX_RADIANCE ceiling, so the only thing that
// must be stopped here is non-finiteness itself; 1.0 as the fallback multiplies envColor
// by exactly nothing. Identity (bit-exact) for every finite ratio.
float SSRT_CubemapNormalizationRatio(float ambientLuminance, float envLuminance)
{
    float ratio = ambientLuminance / max(envLuminance, 1e-4);
    return isFiniteSafe(ratio) ? ratio : 1.0f;
}

#if SSRT_RT_FILL
// (48d) The inverse of TraceReflectCS's octahedral direction word: (A2) Common/OctNormal.hlsli OctDecodeUnorm16 (one decoder per format).

// (48d) The cubemap colour the old fallback gives in direction a_dir (the same textures, mip 0, CubemapNormalization), linear; a_sky false
// leaves the sky part out. Outdoors with skylighting the sky part is added whole: the ray saw the sky, so no occlusion guess.
float3 SSRT_RTEnvColor(float3 a_dir, bool a_sky)
{
    const float dirAmbLum = Color::RGBToLuminance(max(0.0, mul(SharedData::DirectionalAmbient, float4(a_dir, 1.0)))) * Color::ReflectionNormalisationScale;
    float3 color = 0.0;
#   if defined(SKYLIGHTING)
    const bool skylit = !SharedData::InInterior;
#   else
    const bool skylit = false;
#   endif
    [branch] if (skylit)
    {
        const float3 noSky = EnvTexture.SampleLevel(LinearSampler, a_dir, 0);
        const float noSkyLum = Color::RGBToLuminance(EnvTexture.SampleLevel(LinearSampler, a_dir, 15));
        color = lerp(noSky, noSky * SSRT_CubemapNormalizationRatio(dirAmbLum, noSkyLum), CubemapNormalization);
        if (a_sky)
            color += max(EnvReflectionsTexture.SampleLevel(LinearSampler, a_dir, 0) - noSky, 0);
    }
    else if (a_sky)
    {
        // As the old path without skylighting / indoors (EnvReflectionsTexture is the no-sky cubemap indoors).
        color = EnvReflectionsTexture.SampleLevel(LinearSampler, a_dir, 0);
        const float lum = Color::RGBToLuminance(EnvReflectionsTexture.SampleLevel(LinearSampler, a_dir, 15));
        color = lerp(color, color * SSRT_CubemapNormalizationRatio(dirAmbLum, lum), CubemapNormalization);
    }
    else
    {
        color = EnvTexture.SampleLevel(LinearSampler, a_dir, 0);
        const float lum = Color::RGBToLuminance(EnvTexture.SampleLevel(LinearSampler, a_dir, 15));
        color = lerp(color, color * SSRT_CubemapNormalizationRatio(dirAmbLum, lum), CubemapNormalization);
    }
    return Color::IrradianceToLinear(color);
}

// (53o) How far the cubemap texel the land fill matched can be trusted (WaterReflectionChain::CleanTrust's rules on the direction-sampled
// cube): geometry share smoothstep(0.7, 0.95, position w / raw a), convergence smoothstep(0.3, 0.75, raw a), and against its four
// neighbours one texel away: farther than its nearest geometry neighbour (x 1.15 .. 1.5) next to sky = a mixed depth on a silhouette
// (-> 0; without sky beside it a real step: x 0.5), no geometry neighbour at all = a lone speck. a_storedRaw: its position from the
// capture point (units / 1000, as stored).
float SSRT_RTRememberTrust(float3 a_dirC, float4 a_stored, float3 a_storedRaw, float a_rawWeight)
{
    const float geo = saturate(a_stored.w / max(a_rawWeight, 1e-3));
    const float trust = smoothstep(0.7, 0.95, geo) * smoothstep(0.3, 0.75, a_rawWeight);
    float result = 0.0;
    [branch] if (trust > 0.0)
    {
        uint size, sizeY;
        RTCubemapPosition.GetDimensions(size, sizeY);
        const float texel = 2.0 / max(float(size), 1.0);
        const float3 helper = abs(a_dirC.z) < 0.9 ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0);
        const float3 T = normalize(cross(helper, a_dirC));
        const float3 B = cross(a_dirC, T);
        const float dHit = length(a_storedRaw) * 1000.0;
        float dMin = dHit;
        uint sky = 0u, geometry = 0u;
        [unroll] for (uint k = 0u; k < 4u; ++k)
        {
            const float3 offset = (k == 0u ? T : (k == 1u ? -T : (k == 2u ? B : -B))) * texel;
            const float4 n = RTCubemapPosition.SampleLevel(LinearSampler, normalize(a_dirC + offset), 0);
            [flatten] if (n.w >= 0.5)
            {
                dMin = min(dMin, length(n.xyz / max(n.w, 1e-3)) * 1000.0);
                ++geometry;
            }
            else
                ++sky;
        }
        const float jump = smoothstep(1.15, 1.5, dHit / max(dMin, 1.0));
        const float silhouette = 1.0 - jump * (sky > 0u ? 1.0 : 0.5);
        const float isolated = smoothstep(0.0, 1.5, float(geometry));
        result = trust * silhouette * isolated;
    }
    return result;
}

// (48d) The gap fill of one pixel: its weight (0 = the old path), colour (linear, as the fallback's envColor after IrradianceToLinear),
// what it used (1 screen, 2 cubemap matched, 3 cubemap without sky, 4 sky, (48g) 5 the material colour) and the hit distance (-1 = a miss / nothing).
// (53f) a_src: the pixel whose ray is used (its record, direction and shaded colour); the band resolve reuses a neighbour's ray from this
// pixel's own surface point (a_positionWS / a_normalWS / a_roughness). The weight also carries the smooth roughness ramp (no hard cutoff).
float SSRT_RTFill(uint2 a_src, float3 a_positionWS, float3 a_normalWS, float a_roughness, uint2 a_screenSize, uint a_eye, out float3 o_color, out uint o_use,
    out float o_hitDistance)
{
    o_color = 0.0;
    o_use = 0u;
    o_hitDistance = -1.0;
    const uint w0 = RTReflectHit[a_src];
    if ((w0 & (0x80u | kRTRecordWater)) != 0x80u)
        return 0.0;  // not traced (not selected, sky, no reprojected surface), or (53f) a water ray
    const uint type = w0 & 7u;
    if (type == 6u)
        return 0.0;  // nothing within a rough ray's shortened range: unknown, the old path
    const float3 R = OctDecodeUnorm16(RTReflectDir[a_src]);
    const float3 V = -normalize(a_positionWS);
    // The prep's confidence in last frame's normal (0..7), and the ray above this frame's surface; (53f) x the roughness ramp.
    float weight = smoothstep(0.2, 0.7, float((w0 >> 3) & 7u) / 7.0) * smoothstep(0.0, 0.05, dot(a_normalWS, R)) *
                   (1.0 - smoothstep(RTRoughStart, RTRoughEnd, a_roughness));
    [branch] if (RTFlags & kRTFillLobe)
    {
        // Does the ray fit this frame's GGX lobe (a2 = r^4, as the trace and SSR sample it)? xi = the GGX CDF at the ray's half vector
        // (uniform over [0, 1) for samples of this lobe): only the outer tail fades (from 0.85 to 0.97). alpha >= 0.03 keeps mirrors at a
        // few degrees of tolerance (full up to ~4 degrees of half-vector angle, none past ~10).
        const float3 H = normalize(R + V);
        const float c = max(saturate(dot(a_normalWS, H)), 1e-3);
        const float t2 = (1.0 - c * c) / (c * c);
        const float alpha = max(a_roughness * a_roughness, 0.03);
        const float xi = t2 / (alpha * alpha + t2);
        weight *= 1.0 - smoothstep(0.85, 0.97, xi);
    }
    [branch] if (weight <= 0.0)
        return 0.0;
    [branch] if (type == 0u)
    {
        o_color = SSRT_RTEnvColor(R, true);
        o_use = 4u;
        return weight;
    }
    const float distance = f16tof32(w0 >> 16);
    const float3 hitPos = a_positionWS + R * distance;
    o_hitDistance = distance;
    // On screen: the projected hit, where the depth there is the hit's (else something nearer hides it on screen).
    float screenWeight = 0.0;
    float3 screenColor = 0.0;
    const float4 clip = mul(FrameBuffer::CameraViewProj[a_eye], float4(hitPos, 1.0));
    [branch] if (clip.w > 1e-4)
    {
        const float3 ndc = clip.xyz / clip.w;
        const float2 uvHit = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
        [branch] if (all(uvHit > 0.0) && all(uvHit < 1.0) && ndc.z > 0.0 && ndc.z < 1.0)
        {
            const uint2 q = min(uint2(uvHit * float2(a_screenSize)), a_screenSize - 1u);
            const float hitZ = SSRT_NRDViewZ(ndc.z);
            const float tolerance = 16.0 + 0.03 * hitZ;
            const float2 border = smoothstep(0.0, 0.02, uvHit) * smoothstep(0.0, 0.02, 1.0 - uvHit);
            screenWeight = (1.0 - smoothstep(tolerance, 2.0 * tolerance, abs(SSRT_NRDViewZ(DepthTexture[q]) - hitZ))) * border.x * border.y;
            [branch] if (RTFlags & kRTFillStrict)
            {
                // (53p) One-sided: the scene in front of the hit hides it (4 u + 0.5 %, smooth to 2x); behind it the window above.
                const float d = SSRT_NRDViewZ(DepthTexture[q]) - hitZ;
                const float front = 4.0 + 0.005 * hitZ;
                const float2 border5 = smoothstep(0.0, 0.05, uvHit) * smoothstep(0.0, 0.05, 1.0 - uvHit);
                screenWeight = (1.0 - smoothstep(front, 2.0 * front, -d)) * (1.0 - smoothstep(tolerance, 2.0 * tolerance, d)) * border5.x * border5.y;
            }
            [branch] if (screenWeight > 0.0)
            {
                // As an SSR hit (the colour source may be render-sized: see the SSR read below).
                uint colorWidth, colorHeight;
                ScreenColorTextureMips.GetDimensions(colorWidth, colorHeight);
                const float2 colorScale = SharedData::BufferDim.xy / float2(max(colorWidth, 1u), max(colorHeight, 1u));
                screenColor = ScreenColorTextureMips.SampleLevel(LinearSampler, uvHit * FrameBuffer::DynamicResolutionParams1.xy * colorScale, 0).xyz;
                screenColor = filterInf(filterNaN(Color::IrradianceToLinear(screenColor))) * SharedData::ssrtSettings.SpecularMult;
            }
        }
    }
    float3 offColor = 0.0;
    uint offUse = 3u;
    float cubeMatch = 0.0;      // (48h) the position check's match, for Prefer Brighter Cubemap
    float remember = 0.0;       // (53o) Use Remembered Screen Colour: how much the matched capture wins over the material colour
    [branch] if (screenWeight < 1.0)
    {
        // Off screen: the dynamic cubemap in the direction of the hit point from the cubemap's capture position.
        float3 dirC = hitPos + RTCaptureOffset.xyz;
        const float lenC = length(dirC);
        dirC = lenC > 1e-3 ? dirC / lenC : R;
        offColor = SSRT_RTEnvColor(dirC, false);
        [branch] if ((RTFlags & kRTFillMatch) && RTCaptureOffset.w > 0.5)
        {
            const float4 stored = RTCubemapPosition.SampleLevel(LinearSampler, dirC, 0);
            // (48e) Cubemap warm-up fix: the capture is cleared at every loading screen and blends each new capture in by CaptureWeight, so
            // a texel's position (and its validity w, target 1 within 2.5 cells) starts at 0 and reaches its value only after ~5 captures;
            // xyz / w is the captured position from the first capture on (w = 1 once settled: unchanged then).
            const float3 storedRaw = ((RTFlags & kRTFillWarmUp) && stored.w > 0.25) ? stored.xyz / stored.w : stored.xyz;
            const float3 storedPos = storedRaw * 1000.0 - RTCaptureOffset.xyz;  // into this frame's camera space
            const float tolerance = RTMatchMin + RTMatchRelative * length(hitPos);
            const float match = (stored.w > 0.25 ? 1.0 : 0.0) * (1.0 - smoothstep(tolerance, 2.0 * tolerance, length(storedPos - hitPos)));
            [branch] if (match > 0.0)
            {
                float4 raw = RTCubemapRaw.SampleLevel(LinearSampler, dirC, 0);
                // (48e) Likewise the raw colour: alpha (target 1) grows with the same blend, rgb / alpha is the captured colour.
                if (RTFlags & kRTFillWarmUp)
                    raw.rgb /= max(raw.a, 0.25);
                const float3 matched = filterInf(filterNaN(Color::IrradianceToLinear(max(raw.rgb, 0.0)))) * SharedData::ssrtSettings.SpecularMult;
                offColor = lerp(offColor, matched, match);
                offUse = match >= 0.5 ? 2u : 3u;
                cubeMatch = match;
                [branch] if (RTFlags & kRTFillRemember)
                    remember = smoothstep(0.4, 0.6, match) * SSRT_RTRememberTrust(dirC, stored, storedRaw, raw.a);
            }
        }
        // (48g) "Off-screen Hit Color: Material": the hit's own shaded colour (ReflectShadeCS), faded against the cubemap path above by its
        // availability (no material data / copy pending -> the cubemap path, fading in once the copy is ready; never a pop).
        [branch] if (RTFlags & kRTFillMaterial)
        {
            const float4 shade = RTShade[a_src];
            [branch] if (shade.a > 0.0)
            {
                float3 material = filterInf(filterNaN(max(shade.rgb, 0.0))) * SharedData::ssrtSettings.SpecularMult * RTShadeScale;
                // (48h) "Off-screen: Prefer Brighter Cubemap": where the cubemap stored this very point (match from 0.4, full at 0.6) and saw it
                // much brighter than the shading (from 2x, fully at 4x; +0.01 keeps dark noise out), lean on the cubemap: glows, fire and
                // effect planes the RT scene cannot represent. Smooth in both measures (no hard edge); off = 48g exactly.
                [branch] if ((RTFlags & kRTFillPreferBright) && cubeMatch > 0.0)
                {
                    // The matched cubemap colour again (as above; read here so the off path keeps 48g's code exactly).
                    float4 raw = RTCubemapRaw.SampleLevel(LinearSampler, dirC, 0);
                    if (RTFlags & kRTFillWarmUp)
                        raw.rgb /= max(raw.a, 0.25);
                    const float3 cubeMatched = filterInf(filterNaN(Color::IrradianceToLinear(max(raw.rgb, 0.0)))) * SharedData::ssrtSettings.SpecularMult;
                    const float brighter = smoothstep(1.0, 2.0, log2((Color::RGBToLuminance(cubeMatched) + 0.01) / (Color::RGBToLuminance(material) + 0.01)));
                    const float prefer = brighter * smoothstep(0.4, 0.6, cubeMatch);
                    material = lerp(material, cubeMatched, prefer);
                }
                // (53o) Use Remembered Screen Colour: the material only where the remembered colour cannot be trusted.
                const float keep = 1.0 - remember;
                offColor = lerp(offColor, material, saturate(shade.a) * keep);
                if (shade.a * keep >= 0.5)
                    offUse = 5u;
            }
        }
    }
    // (53p) Reflection Owner: a matched hit whose remembered screen colour won is told apart (7; the Use view still shows it as 2).
    if (remember >= 0.5 && offUse == 2u)
        offUse = 7u;
    o_color = lerp(offColor, screenColor, screenWeight);
    o_use = screenWeight >= 0.5 ? 1u : offUse;
    return weight;
}

// (53f) "Band Resolve" (no denoiser needed): a band pixel (roughness >= 0.15, or any pixel that did not trace this frame) takes up to four of
// THIS frame's traced rays from its 3x3 (its own first, then the 4 sides, then the corners), each reused from this pixel's own surface point
// (its direction and hit distance: SSRT_RTFill with a_src = the neighbour), weighted by how surely the neighbour is the same surface: the
// distance from this pixel's plane (tolerance 4 units + 2 % of the distance), the normals' agreement and the roughness difference, times a
// small spatial tent. Purely spatial, current frame only (nothing multiplies ambient: hard constraint #3 untouched); the result is radiance
// for the specular chain like any gap fill. Mirrors that traced keep their own ray (deterministic, no blur). Off: the own ray only (the prep
// then traces every selected pixel).
float SSRT_RTResolve(uint2 a_pixel, float3 a_positionWS, float3 a_normalWS, float a_roughness, uint2 a_screenSize, uint a_eye, out float3 o_color, out uint o_use,
    out float o_hitDistance)
{
    o_color = 0.0;
    o_use = 0u;
    o_hitDistance = -1.0;
    float result = 0.0;
    const bool selfTraced = (RTReflectHit[a_pixel] & (0x80u | kRTRecordWater)) == 0x80u;
    const bool naSelf = SSRT_RTNoAnswer(a_pixel);  // (U1-3) only neighbours of its surface identity (above)
    const uint naId = naSelf ? SSRT_RTIdentity(a_pixel) : 0u;
    [branch] if (!(RTResolve & kRTResolveOn) || (selfTraced && a_roughness < 0.15))
    {
        result = SSRT_RTFill(a_pixel, a_positionWS, a_normalWS, a_roughness, a_screenSize, a_eye, o_color, o_use, o_hitDistance);
    }
    else
    {
        static const int2 kOffsets[9] = { int2(0, 0), int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1), int2(1, 1), int2(-1, 1), int2(1, -1), int2(-1, -1) };
        static const float kTent[9] = { 1.0, 0.6, 0.6, 0.6, 0.6, 0.35, 0.35, 0.35, 0.35 };
#if defined(HR_ONE_RULE)
        const float tolerance = SSRT_GATHER_TOLERANCE(a_positionWS);
#else
        const float tolerance = 4.0 + 0.02 * length(a_positionWS);
#endif
        const int2 maxQ = int2(a_screenSize) - 1;
        float sumB = 0.0, sumBF = 0.0, best = 0.0;
        float3 sumC = 0.0;
        uint taken = 0u;
        [loop] for (uint k = 0u; k < 9u; ++k)
        {
            const int2 q = clamp(int2(a_pixel) + kOffsets[k], int2(0, 0), maxQ);
            float b = 0.0;
            [branch] if (taken < 4u && (k == 0u || any(q != int2(a_pixel))) && (RTReflectHit[q] & (0x80u | kRTRecordWater)) == 0x80u &&
                         (!naSelf || NaIdentityMatch(naId, SSRT_RTIdentity(uint2(q)))))
                b = kTent[k];
            [branch] if (b > 0.0 && k > 0u)
            {
                const float dq = DepthTexture[q].x;
                const float2 uvq = (float2(q) + 0.5) * SharedData::BufferDim.zw * FrameBuffer::DynamicResolutionParams2.xy;
                float4 Pq = mul(FrameBuffer::CameraViewProjInverse[a_eye], float4(2.0 * float2(uvq.x, 1.0 - uvq.y) - 1.0, dq, 1.0));
                Pq.xyz /= Pq.w;
                float3 nq;
                float rq;
                GetNormalRoughness(uint2(q), nq, rq);
                nq = normalize(mul(FrameBuffer::CameraViewInverse[a_eye], float4(nq, 0.0)).xyz);
                const float plane = abs(dot(Pq.xyz - a_positionWS, a_normalWS));
#if defined(HR_ONE_RULE)
                b *= (SSRT_IS_FAR_PLANE(dq) ? 0.0 : 1.0) * SSRT_GATHER_AGREE(plane, tolerance, nq, a_normalWS) *
#else
                b *= (SSRT_IS_FAR_PLANE(dq) ? 0.0 : 1.0) * (1.0 - smoothstep(0.5 * tolerance, tolerance, plane)) * smoothstep(0.8, 0.95, dot(nq, a_normalWS)) *
#endif
                     (1.0 - smoothstep(0.08, 0.2, abs(clamp(rq, 0.02, 1.0) - a_roughness)));
            }
            [branch] if (b >= 0.01)
            {
                ++taken;
                float3 c;
                uint u;
                float hd;
                const float f = SSRT_RTFill(uint2(q), a_positionWS, a_normalWS, a_roughness, a_screenSize, a_eye, c, u, hd);
                sumB += b;
                sumBF += b * f;
                sumC += (b * f) * c;
                [flatten] if (b * f > best)
                {
                    best = b * f;
                    o_use = u;
                    o_hitDistance = hd;
                }
            }
        }
        [branch] if (sumB > 0.0 && sumBF > 0.0)
        {
            o_color = sumC / sumBF;
            result = sumBF / sumB;
        }
    }
    return result;
}

// (53h) The band resolve with the new parts, shared by the ray march (Firefly Clamp without RT Smoothing: a_smooth false) and RT
// Smoothing's pass A (ssrt_rt_smooth.hlsl, a_smooth true):
//  - taps: 53g's 3x3 (own, sides, corners; tent 1 / 0.6 / 0.35, same plane / normal / roughness test, at most 4); a_smooth: at most 9,
//    and where the 3x3 holds fewer than 3 traced rays (one ray per 2x2: the class-3 lattice) also the 5x5 ring (stride-2 grid taps, 0.25
//    on the axes, 0.15 else), so a 2x2-traced pixel sees 4-9 rays instead of 1-4;
//  - a_firefly: each sample's luminance at most 4x the (b f weighted) mean of the other samples; a sample on its own at most 4x a_envLum
//    (the cubemap there; a_envLum < 0: no limit); a_historyLum (>= 0: this pixel's smoothed value last frame, RT Smoothing) raises both limits to
//    4x it: a bright reflection that comes back every frame keeps its light, a lone speck does not;
//  - the colour average weighted by b f (53h measured a luminance weighting at -8 .. -60 % on bright reflections: left out, the clamp does it);
//    the weight as 53g (sum b f / sum b);
//  - o_hitDistance: the b f weighted mean distance of the samples that hit (-1 none), o_hitShare their share of sum b f.
// Purely spatial, this frame's rays only (hard constraint #3 untouched: nothing here multiplies ambient).
float SSRT_RTGather(uint2 a_pixel, float3 a_positionWS, float3 a_normalWS, float a_roughness, uint2 a_screenSize, uint a_eye, bool a_smooth, bool a_firefly,
    float a_envLum, float a_historyLum, out float3 o_color, out uint o_use, out float o_hitDistance, out float o_hitShare)
{
    o_color = 0.0;
    o_use = 0u;
    o_hitDistance = -1.0;
    o_hitShare = 0.0;
    static const int2 kOffsets[25] = { int2(0, 0), int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1), int2(1, 1), int2(-1, 1), int2(1, -1), int2(-1, -1),
        int2(2, 0), int2(-2, 0), int2(0, 2), int2(0, -2), int2(2, 1), int2(2, -1), int2(-2, 1), int2(-2, -1), int2(1, 2), int2(-1, 2), int2(1, -2), int2(-1, -2),
        int2(2, 2), int2(-2, 2), int2(2, -2), int2(-2, -2) };
    const uint maxTaken = a_smooth ? 9u : 4u;
    const bool naSelf = SSRT_RTNoAnswer(a_pixel);  // (U1-3) only neighbours of its surface identity (above)
    const uint naId = naSelf ? SSRT_RTIdentity(a_pixel) : 0u;
#if defined(HR_ONE_RULE)
    const float tolerance = SSRT_GATHER_TOLERANCE(a_positionWS);
#else
    const float tolerance = 4.0 + 0.02 * length(a_positionWS);
#endif
    const int2 maxQ = int2(a_screenSize) - 1;
    float3 sampleColor[9];
    float sampleBF[9];
    float sampleDistance[9];
    uint sampleUse[9];
    [unroll] for (uint s0 = 0u; s0 < 9u; ++s0)
    {
        sampleColor[s0] = 0.0;
        sampleBF[s0] = 0.0;
        sampleDistance[s0] = -1.0;
        sampleUse[s0] = 0u;
    }
    float sumB = 0.0;
    uint taken = 0u;
    uint ring1Traced = 0u;
    [loop] for (uint k = 0u; k < 25u; ++k)
    {
        [branch] if (k == 9u && !(a_smooth && ring1Traced >= 1u && ring1Traced < 3u))
            break;  // the 5x5 ring only for the class-3 lattice (RT Smoothing; at least one ray in the 3x3, else nothing traces here)
        const int2 q = clamp(int2(a_pixel) + kOffsets[k], int2(0, 0), maxQ);
        const bool traced = (k == 0u || any(q != int2(a_pixel))) && (RTReflectHit[q] & (0x80u | kRTRecordWater)) == 0x80u &&
                            (!naSelf || NaIdentityMatch(naId, SSRT_RTIdentity(uint2(q))));
        if (k < 9u && traced)
            ++ring1Traced;
        float b = 0.0;
        [branch] if (taken < maxTaken && traced)
            b = k == 0u ? 1.0 : (k < 5u ? 0.6 : (k < 9u ? 0.35 : (k < 13u ? 0.25 : 0.15)));
        [branch] if (b > 0.0 && k > 0u)
        {
            const float dq = DepthTexture[q].x;
            const float2 uvq = (float2(q) + 0.5) * SharedData::BufferDim.zw * FrameBuffer::DynamicResolutionParams2.xy;
            float4 Pq = mul(FrameBuffer::CameraViewProjInverse[a_eye], float4(2.0 * float2(uvq.x, 1.0 - uvq.y) - 1.0, dq, 1.0));
            Pq.xyz /= Pq.w;
            float3 nq;
            float rq;
            GetNormalRoughness(uint2(q), nq, rq);
            nq = normalize(mul(FrameBuffer::CameraViewInverse[a_eye], float4(nq, 0.0)).xyz);
            const float plane = abs(dot(Pq.xyz - a_positionWS, a_normalWS));
#if defined(HR_ONE_RULE)
            b *= (SSRT_IS_FAR_PLANE(dq) ? 0.0 : 1.0) * SSRT_GATHER_AGREE(plane, tolerance, nq, a_normalWS) *
#else
            b *= (SSRT_IS_FAR_PLANE(dq) ? 0.0 : 1.0) * (1.0 - smoothstep(0.5 * tolerance, tolerance, plane)) * smoothstep(0.8, 0.95, dot(nq, a_normalWS)) *
#endif
                 (1.0 - smoothstep(0.08, 0.2, abs(clamp(rq, 0.02, 1.0) - a_roughness)));
        }
        [branch] if (b >= 0.01)
        {
            float3 c;
            uint u;
            float hd;
            const float f = SSRT_RTFill(uint2(q), a_positionWS, a_normalWS, a_roughness, a_screenSize, a_eye, c, u, hd);
            sumB += b;
            sampleColor[taken] = c;
            sampleBF[taken] = b * f;
            sampleDistance[taken] = hd;
            sampleUse[taken] = u;
            ++taken;
        }
    }
    float sumBF = 0.0, sumL = 0.0;
    [loop] for (uint s1 = 0u; s1 < taken; ++s1)
    {
        sumBF += sampleBF[s1];
        sumL += sampleBF[s1] * Color::RGBToLuminance(sampleColor[s1]);
    }
    float result = 0.0;
    [branch] if (sumB > 0.0 && sumBF > 0.0 && a_firefly)
    {
        uint carrying = 0u;
        [loop] for (uint s2 = 0u; s2 < taken; ++s2)
            carrying += sampleBF[s2] > 0.0 ? 1u : 0u;
        float clampedSumL = 0.0;
        [loop] for (uint s3 = 0u; s3 < taken; ++s3)
        {
            const float L = Color::RGBToLuminance(sampleColor[s3]);
            float limit = 3.0e38;
            [branch] if (carrying >= 2u)
            {
                const float others = sumBF - sampleBF[s3];
                limit = others > 1e-6 ? kRTFireflyRatio * max(max(sumL - sampleBF[s3] * L, 0.0) / others, a_historyLum) : 3.0e38;
            }
            else if (a_envLum >= 0.0)
            {
                limit = kRTFireflyRatio * max(max(a_envLum, 1e-4), a_historyLum);
            }
            [flatten] if (L > limit)
                sampleColor[s3] *= limit / L;
            clampedSumL += sampleBF[s3] * min(L, limit);
        }
        sumL = clampedSumL;
    }
    [branch] if (sumB > 0.0 && sumBF > 0.0)
    {
        const float meanL = max(sumL / sumBF, 1e-4);
        float3 sumC = 0.0;
        float sumU = 0.0, best = 0.0, sumHit = 0.0, sumHitD = 0.0;
        [loop] for (uint s4 = 0u; s4 < taken; ++s4)
        {
            const float u = sampleBF[s4];  // (53h) not luminance-weighted: measured -8 .. -60 % on bright reflections (rt53h-offline); the clamp does it
            sumC += u * sampleColor[s4];
            sumU += u;
            [flatten] if (sampleBF[s4] > best)
            {
                best = sampleBF[s4];
                o_use = sampleUse[s4];
            }
            [flatten] if (sampleDistance[s4] > 0.0)
            {
                sumHit += sampleBF[s4];
                sumHitD += sampleBF[s4] * sampleDistance[s4];
            }
        }
        o_color = sumU > 0.0 ? sumC / sumU : 0.0;
        o_hitDistance = sumHit > 0.0 ? sumHitD / sumHit : -1.0;
        o_hitShare = sumHit / sumBF;
        result = sumBF / sumB;
    }
    return result;
}

// (53h) The ray march's RT colour of one pixel: 53g's SSRT_RTResolve exactly unless Firefly Clamp is on (then SSRT_RTGather's 3x3 with
// the clamp; the pixel's own-ray path keeps 53g's rule: mirrors that traced use their own ray, never clamped; Band Resolve off: a rough pixel's own ray is alone: 4x the cubemap).
float SSRT_RTResolveMarch(uint2 a_pixel, float3 a_positionWS, float3 a_normalWS, float a_roughness, uint2 a_screenSize, uint a_eye, float a_envLum, out float3 o_color,
    out uint o_use, out float o_hitDistance, out float o_hitShare)
{
    o_hitShare = 1.0;
    float result;
    [branch] if (!(RTResolve & kRTResolveFirefly))
    {
        result = SSRT_RTResolve(a_pixel, a_positionWS, a_normalWS, a_roughness, a_screenSize, a_eye, o_color, o_use, o_hitDistance);
        o_hitShare = o_hitDistance > 0.0 ? 1.0 : 0.0;
    }
    else
    {
        const bool selfTraced = (RTReflectHit[a_pixel] & (0x80u | kRTRecordWater)) == 0x80u;
        [branch] if (!(RTResolve & kRTResolveOn) || (selfTraced && a_roughness < 0.15))
        {
            result = SSRT_RTFill(a_pixel, a_positionWS, a_normalWS, a_roughness, a_screenSize, a_eye, o_color, o_use, o_hitDistance);
            const float L = Color::RGBToLuminance(o_color);
            const float limit = kRTFireflyRatio * max(a_envLum, 1e-4);
            [flatten] if (a_roughness >= 0.15 && L > limit)
                o_color *= limit / L;
            o_hitShare = o_hitDistance > 0.0 ? 1.0 : 0.0;
        }
        else
        {
            result = SSRT_RTGather(a_pixel, a_positionWS, a_normalWS, a_roughness, a_screenSize, a_eye, false, true, a_envLum, -1.0, o_color, o_use, o_hitDistance, o_hitShare);
        }
    }
    return result;
}
#endif

// (53h) ssrt_rt_smooth.hlsl includes this file for its declarations and helpers (SSRT_RT_SMOOTH 1 = pass A, 2 = pass B) and has its own
// entry point.
#if !defined(SSRT_RT_SMOOTH)
[numthreads(8, 8, SAMPLES_PER_PIXEL)] void main(uint3 groupID : SV_GroupID,
                                                uint3 groupThreadID : SV_GroupThreadID,
                                                uint3 DTid : SV_DispatchThreadID)
{
    // (audit #7) The render extent, on every permutation -- the traversal grid, the
    // pyramid's valid area and the dispatch all agree on it. Matches the renderDim in
    // ssrt_preprocess_depth.hlsl and Util::ConvertToDynamic on the C++ side, so the
    // truncation lands on the same texel.
    const uint2 screen_size = uint2(SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy);
    uint2 coords = DTid.xy;
#if defined(SSRT_SPECULAR)
    uint sample_id = 0;
#else
    uint sample_id = groupThreadID.z;
#endif
    float3 debug;

    float4 outColor = float4(0, 0, 0, 0);

    // (batch 12) THE THREE COORDINATES A SPARSE LANE HAS, AND WHY THEY ARE NOT THE SAME NUMBER.
    //
    // `coords` is the *compact* grid coordinate. It addresses the three output UAVs and nothing
    // else, so on the sparse paths every store below writes the compact surfaces unchanged --
    // the output block at the bottom of this file needs no edit at all.
    //
    // `gbufferCoords` is the full-resolution pixel this lane stands for. Everything that reads a
    // full-resolution G-buffer -- depth, normal/roughness, albedo, SSGI's AO -- and the `uv` the
    // ray origin is built from must use it, or the lane would trace a ray for one pixel out of
    // another pixel's surface data.
    //
    // `SSRT_NOISE_COORDS` seeds the sampling sequences (SampleRandomVector2DBaked and the
    // skylighting STBN lookup). Under checkerboard it is the full-resolution pixel, because a
    // checkerboard sample really is one and the blue-noise pattern was authored for that grid --
    // which also makes each traced ray identical to the one the full-resolution pass would have
    // traced. Under half resolution there is no full-resolution pixel to be had: the
    // representative subpixel jitters between the four as the geometry moves, so seeding from it
    // would sample the noise texture at an irregular subset and destroy both its spectrum and its
    // frame-to-frame stability. The compact grid is contiguous, which is what blue noise wants.
    //
    // Spelled as macros rather than as `const uint2` locals, and that is load bearing rather than
    // stylistic: on the default path both expand textually to `coords.xy`, so the token stream
    // fxc sees for every non-sparse permutation -- the diffuse one, the specular one and the
    // SHARC ones -- is exactly the one it saw before this batch, and the generated code is
    // bit-identical rather than merely equivalent. Introducing the aliases as locals instead
    // produced identical *values* but let O3 reassociate an unrelated saturate in the specular
    // permutation, which is precisely the kind of "equivalent but not identical" the Full-mode
    // proof is not allowed to contain.
#if defined(SSRT_SPARSE_HALFRES)
    // A half-resolution lane must stand for one *real* surface point, not for an average of its
    // 2x2 block, and which point is forced rather than chosen.
    //
    // The traversal's finest level is mip 1, whose value is the *minimum* over the block, so the
    // ray origin's depth is the nearest of the four subpixels; there is nothing to decide about
    // that. What is decidable is which subpixel supplies the uv, the normal and the albedo, and
    // pairing the minimum depth with a farther subpixel is a defect and not a nuance: the origin
    // would land *behind* the surface mip 1 records, SSRT_AdvanceRay reads `surface_z >
    // position.z` as "below the surface" (i.e. an instant hit at the origin), and
    // SSRT_ValidateHit then throws that hit away as a self-hit. Every block straddling a depth
    // discontinuity would come back as a miss -- a wholesale false-miss along every silhouette
    // in the frame.
    //
    // So resolve the argmin explicitly and take uv, depth, normal and albedo from that one
    // full-resolution pixel. Then mip 1's value *is* that pixel's own depth, the grazing-angle
    // origin bias below pushes the origin off the surface by exactly the margin the
    // full-resolution path enjoys, and the first advance behaves identically.
    //
    // Ties resolve to the lowest subpixel index, which keeps the choice deterministic frame to
    // frame. Reading mip 0 out of bounds is safe: the pyramid holds the far plane there
    // (audit #8), so an out-of-range subpixel simply never wins the argmin.
    const int2 blockBase = int2(coords.xy) * 2;
    const float4 blockDepths = float4(
        SSRT_LoadDepth(blockBase, 0),
        SSRT_LoadDepth(blockBase + int2(1, 0), 0),
        SSRT_LoadDepth(blockBase + int2(0, 1), 0),
        SSRT_LoadDepth(blockBase + int2(1, 1), 0));
    const float blockDepthMin = min(min(blockDepths.x, blockDepths.y), min(blockDepths.z, blockDepths.w));
    int2 repOffset = int2(1, 1);
    if (blockDepths.z == blockDepthMin)
        repOffset = int2(0, 1);
    if (blockDepths.y == blockDepthMin)
        repOffset = int2(1, 0);
    if (blockDepths.x == blockDepthMin)
        repOffset = int2(0, 0);
    const uint2 gbufferCoords = uint2(blockBase + repOffset);
#   define SSRT_GBUFFER_COORDS gbufferCoords
#   define SSRT_NOISE_COORDS coords.xy
#elif defined(SSRT_SPARSE_CHECKERBOARD)
    const uint2 gbufferCoords = uint2(SSRT_SparseCheckerColumn(coords.xy), coords.y);
#   define SSRT_GBUFFER_COORDS gbufferCoords
#   define SSRT_NOISE_COORDS gbufferCoords
#else
#   define SSRT_GBUFFER_COORDS coords.xy
#   define SSRT_NOISE_COORDS coords.xy
#endif

    float2 uv = float2(SSRT_GBUFFER_COORDS + 0.5) * SharedData::BufferDim.zw * FrameBuffer::DynamicResolutionParams2.xy;
    uint eyeIndex = Stereo::GetEyeIndexFromTexCoord(uv);

    // (audit P1) Sky / far-plane early-out.
    // Nothing computed for a far-plane pixel can reach the frame: the diffuse
    // composite multiplies the SSRT result by the albedo G-buffer, which is cleared
    // to 0 wherever no deferred geometry was rasterised (Sky.hlsl writes colour /
    // motion vectors / normals only), and the specular path is consumed through the
    // same albedo-gated deferred composite. Today those pixels still run the full
    // 128-step Hi-Z traversal plus the cubemap + skylighting fallback on a garbage
    // normal, and (because `occlusion` defaults to 1 whenever the ray leaves the
    // screen) frequently emit *full* cubemap radiance with confidence 1 -- which the
    // SVGF spatial filter then bleeds onto the geometry along sky silhouettes.
    // Folding this into `valid_ray` skips the traversal and the fallback and writes a
    // plain 0 instead.
    // NOTE: deliberately *not* an early `return`. The diffuse permutation
    // synchronises `samples[]` across the SAMPLES_PER_PIXEL thread-group z-slices with
    // GroupMemoryBarrierWithGroupSync(); bailing out of a subset of the group's
    // (x, y) lanes would make that barrier non-uniform. Writing 0 (instead of leaving
    // the target untouched) also keeps the ping-pong denoiser textures deterministic.
#if defined(SSRT_SPARSE_HALFRES)
    // Identical to DepthTexture[gbufferCoords] inside the render sub-rect -- the argmin subpixel
    // is by construction the one holding the block minimum -- and correctly the far plane
    // outside it, so it doubles as the sky test for a fully off-screen block.
    float depth = blockDepthMin;
#else
    float depth = DepthTexture[SSRT_GBUFFER_COORDS].x;
#endif
    const bool is_far_plane = SSRT_IS_FAR_PLANE(depth);

    float3 normalVS;
    float roughness;
    GetNormalRoughness(SSRT_GBUFFER_COORDS, normalVS, roughness);
    // (batch 11, item A) The un-clamped roughness, which is what the retired pack pass fed
    // REBLUR_FrontEnd_GetNormHitDist: it read the G-buffer itself and computed
    // saturate(1 - glossiness), where the clamp below would have lifted a mirror-smooth pixel to
    // 0.02 and moved _NRD_GetSpecMagicCurve with it. GetNormalRoughness returns exactly
    // 1 - glossiness and glossiness comes out of a UNORM texture, so the value here is in [0, 1]
    // by construction and the pack's saturate() was a no-op -- i.e. this is the same number.
    const float nrdFrontEndRoughness = roughness;
    roughness = clamp(roughness, 0.02f, 1.0f);

#if !defined(SSRT_SPECULAR)
    float3 albedo = AlbedoTexture[SSRT_GBUFFER_COORDS].xyz;
#endif

    bool is_mirror = IsMirrorReflection(roughness);
    int most_detailed_mip = HIZ_MIN_MIP;
    float2 mip_resolution = SSRT_GetMipResolution(screen_size, most_detailed_mip);
    float z = SSRT_LoadDepth(uv * mip_resolution, most_detailed_mip);  // (audit #7) no rescale
    float3 screen_uv_space_ray_origin = float3(uv, z);
    float3 view_space_ray = ScreenSpaceToViewSpace(screen_uv_space_ray_origin, FrameBuffer::CameraProjInverse[eyeIndex]);
#if !defined(SSRT_SPECULAR)
    // (batch 1, item 2) The world-space length the encoding's half-way point stands for, i.e.
    // SSRT_HITT_REF_TEXELS texels measured in game units at this pixel's depth. The per-sample
    // encode below is then one mad and one divide: u = L / (L + hitDistRefWorld).
    //
    // texelWorldSize = viewZ * 2 / (P00 * renderWidth): the world width of one render texel at
    // this pixel's depth, taken from the projection and the render extent rather than from an
    // assumed FOV. That is the same construction ssrt_temporal.hlsl's plane tolerance uses, and
    // CameraProj is the field ProjectPosition / ProjectDirection below already depend on every
    // frame, so nothing new is being trusted. Computed here, before the grazing-angle origin
    // bias moves view_space_ray: the bias is 1.4 game units at z = 1000 and at most ~14 at
    // grazing, i.e. under 2% of a reference length that only has to be right to a texel.
    //
    // abs() on both terms so neither axis-sign convention can matter, and the max() floor keeps
    // the reference length positive for a degenerate projection or a point on the near plane. A
    // pixel there encodes u ~ 1, i.e. "treat this as a distant hit", which is the direction that
    // leaves the kernel at its unmodified width.
#   if defined(VR)
    const float hitDistWidthPerEye = float(screen_size.x) * 0.5f;  // each eye owns half the buffer
#   else
    const float hitDistWidthPerEye = float(screen_size.x);
#   endif
    const float hitDistTexelWorld = abs(view_space_ray.z) * 2.0f /
                                    max(abs(FrameBuffer::CameraProj[eyeIndex][0][0]) * hitDistWidthPerEye, 1e-6f);
    const float hitDistRefWorld = max(hitDistTexelWorld * SSRT_HITT_REF_TEXELS, 1e-6f);
#endif
    float3 world_space_normal = normalize(mul(FrameBuffer::CameraViewInverse[eyeIndex], float4(normalVS, 0)).xyz);
    float3 view_space_surface_normal = normalVS;
    float3 view_space_ray_direction = normalize(view_space_ray);
    // (audit #4) Offsetting purely along the surface normal produces almost no *depth*
    // offset on a grazing surface, which is precisely where one is needed.
    //
    // View space here is right-handed with +z forward and the depth buffer is not
    // inverted (see SSRT_IS_FAR_PLANE). The old `N * NormalBias * z * GAME_UNIT_TO_M`
    // moves the origin by 0.001428 * z * N, whose NDC depth component is
    // ~ n * 0.001428 * N.z / z: at n = 15, z = 1000 that is 2.1e-5 * N.z. On a grazing
    // surface |N.z| -> 0 and the offset vanishes, while the same surface's per-pixel NDC
    // depth gradient reaches ~1e-4. The very first `above_surface = surface_z >
    // position.z` test then fails, current_t never advances, the mip walks down to -1 and
    // the traversal returns position ~= origin -- a self-intersection reported as a hit
    // one texel from the origin. That is the mechanism behind the "grazing ground is
    // black and noisy" symptom, and (via #5) behind the accidental contact darkening.
    //
    // Two corrections, both scoped to grazing angles so the near-normal behaviour the
    // contact regions depend on is untouched:
    //
    //  * tilt the offset direction from N towards the camera by mixing in
    //    -view_space_ray_direction. Motion towards the camera reduces view z directly,
    //    independent of the incidence angle. At near-normal incidence N ~= -D already, so
    //    normalize(N - D) ~= N and nothing changes; at grazing it becomes a 45-degree
    //    blend with a full-strength depth component. Normalising is a deliberate
    //    departure from the audit's reference expression, which leaves the raw difference
    //    (length 2 at normal incidence, 1.41 at grazing) and would silently double the
    //    bias everywhere -- weakening exactly the short-range contact hits that carry
    //    the hair/foliage look.
    //
    //  * scale by 1 / max(|N.D|, 0.1). The depth gradient the bias has to clear grows as
    //    tan(incidence) ~ 1 / |N.D|, so this tracks it instead of fighting it, capped at
    //    10x. At z = 1000 the offset goes from 1.4 game units of which almost none is
    //    depth, to ~14 units almost all of which is -- about three texels of grazing
    //    gradient, enough for the first advance to clear the surface.
    const float view_space_normal_dot_ray = dot(view_space_surface_normal, view_space_ray_direction);
    float3 view_space_bias_direction = view_space_surface_normal - view_space_ray_direction;
    // Degenerate only for N == D, i.e. a normal facing exactly away from the camera; the
    // rsqrt form keeps it finite without a branch.
    view_space_bias_direction *= rsqrt(max(dot(view_space_bias_direction, view_space_bias_direction), 1e-8));
    view_space_ray += view_space_bias_direction * NormalBias * view_space_ray.z * GAME_UNIT_TO_M / max(abs(view_space_normal_dot_ray), 0.1);
    float pdf;
    float3 view_space_reflected_direction = SampleReflectionVector(view_space_ray_direction, view_space_surface_normal, roughness, SSRT_NOISE_COORDS, sample_id, SAMPLES_PER_PIXEL, pdf);
    screen_uv_space_ray_origin = ProjectPosition(view_space_ray, FrameBuffer::CameraProj[eyeIndex]);
    float3 screen_space_ray_direction = ProjectDirection(view_space_ray, view_space_reflected_direction, screen_uv_space_ray_origin, FrameBuffer::CameraProj[eyeIndex]);
    float3 world_space_reflected_direction = mul(FrameBuffer::CameraViewInverse[eyeIndex], float4(view_space_reflected_direction, 0)).xyz;
    float3 world_space_origin = mul(FrameBuffer::CameraViewInverse[eyeIndex], float4(view_space_ray, 1)).xyz;
    float world_ray_length = 0.0;
    // (audit #7) `screen_size` is already the render extent, i.e. the dispatch's own
    // bound, so the rescale is gone. The `coords >= int2(0, 0)` half is gone with it:
    // `coords` is uint2, so it was vacuously true, and comparing it against an int2 was
    // two of the file's signed/unsigned warnings (X3203).
    // (batch 12) The dispatch's own bound is the compact extent on the sparse paths, and
    // SSRT_GetSparseExtent applies the same floor rule mip 1 of the pyramid was built under. A
    // macro for the same reason SSRT_GBUFFER_COORDS is one: on the default path the test below is
    // textually `all(coords < screen_size)`, the expression that was always there.
#if defined(SSRT_SPARSE)
    const uint2 raymarch_extent = SSRT_GetSparseExtent(screen_size);
#   define SSRT_RAYMARCH_EXTENT raymarch_extent
#else
#   define SSRT_RAYMARCH_EXTENT screen_size
#endif
    bool valid_ray = all(coords < SSRT_RAYMARCH_EXTENT) && !is_far_plane;  // (audit P1)
#if defined(SSRT_SPECULAR)
    // (batch 28) Skip the march where the GGX lobe is wide enough that the prefiltered cubemap
    // is already the same answer. Joining valid_ray rather than returning early is deliberate:
    // this is the one gate every non-hit path already funnels through, so a skipped pixel ends
    // on confidence 0 and the composite falls back exactly as it does for a ray that left the
    // screen -- no new path, no new state.
    //
    // Correct by construction in a way the diffuse side never was: vanilla specular already
    // comes from the cubemap, along the same reflection vector and in the same units, so this
    // picks the cheaper estimator of one quantity rather than deleting one estimator and hoping
    // another covers it. The cubemap has no parallax, though, which is why the gate belongs at
    // high roughness only -- a polished floor at roughness 0.05 would show the difference at once.
    valid_ray = valid_ray && roughness <= SpecularMaxRoughness;
#endif
    // (batch 36f) Distance limit: past DistanceCapEnd the pixel is not traced at all. Joining
    // valid_ray (not returning) for the reason the sky test above gives: the diffuse permutation's
    // LDS barrier must stay uniform. The pixel then ends exactly like a sky pixel -- radiance 0,
    // confidence 0 -- which under ambient reinjection keeps the full vanilla ambient (diffuse) and
    // makes DeferredCompositeCS use the cubemap (specular). NRD is given the same limit as its
    // denoisingRange, so it skips these pixels too.
#if SSRT_RT_FILL
    // (48d) "Also Beyond SSR Distance": past the limit the march is skipped but the pixel still takes the fallback (+ gap fill).
    bool rtBeyond = false;
    float4 rtDebug = 0.0;
    // (53p) Mirrors: the RT colour owns this pixel (below the ramp's end); a fully owned pixel whose own mirror ray traced (confidence 7, a real hit
    // or miss) skips the screen march: its colour comes from that ray alone (the screen colour still wins where the hit is visible: SSRT_RTFill).
    const bool rtOwn = (RTFlags & kRTFillMirrorOwn) && roughness < RTRoughEnd;
    bool rtOwnSkip = false;
    [branch] if (rtOwn && roughness < RTRoughStart)
    {
        const uint ownHit = RTReflectHit[coords.xy];
        rtOwnSkip = (ownHit & (0x80u | kRTRecordWater)) == 0x80u && (ownHit & 7u) != 6u && ((ownHit >> 3) & 7u) == 7u;
    }
    [branch] if (DistanceCapEnd > 0.0f)
    {
        const bool beyondCap = SSRT_NRDViewZ(depth) >= DistanceCapEnd;
        if (RTFlags & kRTFillBeyond)
            rtBeyond = beyondCap;
        else
            valid_ray = valid_ray && !beyondCap;
    }
#else
    [branch] if (DistanceCapEnd > 0.0f)
        valid_ray = valid_ray && SSRT_NRDViewZ(depth) < DistanceCapEnd;
#endif
    uint hit_counter = 0;
    float3 hit = float3(0.0, 0.0, 0.0);
    float confidence = 0.0;
    float3 world_space_hit = float3(0.0, 0.0, 0.0);
    float3 world_space_ray = float3(0.0, 0.0, 0.0);

    float4 positionWS = float4(2 * float2(uv.x, -uv.y + 1) - 1, depth, 1);
	positionWS = mul(FrameBuffer::CameraViewProjInverse[eyeIndex], positionWS);
	positionWS.xyz = positionWS.xyz / positionWS.w;

#if !defined(SSRT_SPECULAR)
    // (batch 1, item 2) "As distant as the encoding can say", i.e. the full kernel, and it is
    // the value every path that does not produce a screen-space hit ends on:
    //
    //   * a ray that missed. Its radiance came from the cubemap / skylighting fallback, i.e.
    //     from the environment at effectively infinite distance, whose irradiance field varies
    //     over the scale of the sky rather than of local geometry. Wide averaging there is both
    //     safe and wanted -- it is the "远命中/miss = 大核敢抹" half of the mechanism.
    //   * a ray whose hit was rejected by SSRT_ValidateHit (confidence 0), including the
    //     back-face case. There is no screen-space radiance for that direction either, so the
    //     value that reaches the frame is again the fallback's.
    //   * the SHARC cache hit below, which answers from the world-space radiance cache and never
    //     runs a screen-space march at all.
    //   * a far-plane or out-of-bounds lane, whose pixel the whole denoiser chain early-outs on.
    //
    // Writing 0 for these instead would be the exact inverse of the intent: it would pin the
    // narrowest kernel onto precisely the fallback-dominated, lowest-variance, most
    // spatially-smooth regions of the screen, and leave the full kernel only where the signal
    // has real geometric structure.
    float hit_norm = 1.0f;
#endif
#if SSRT_USE_SAMPLE_LDS
    samples[SSRT_SAMPLE_SLOT][sample_id] = 0.f;
    hitNorms[SSRT_SAMPLE_SLOT][sample_id] = 1.0f;
#else
    float4 localSample = 0.f;  // (audit P4) single sample per pixel, no LDS needed
#endif
#if defined(SSRT_SPECULAR)
    float hit_distance = 65536;  // "no hit"; fed to DLSS-RR as the specular hit distance
    // (53p) Reflection Owner: not traced (sky lane aside) = DeferredCompositeCS takes the dynamic cubemap.
#   if defined(DYNAMIC_CUBEMAPS)
    float3 ownerMix = ReflectionOwner::kCube;
#   else
    float3 ownerMix = ReflectionOwner::kEngineSky;
#   endif
#   if SSRT_RT_FILL
    // (53h) Stable Hit Distance for NRD: REBLUR's normalised hit distance = lerp(SSR's, rtNormValue, rtNormBlend); the R32 guide's distance.
    float rtNormBlend = 0.0, rtNormValue = 1.0, rtGuideDistance = -1.0;
#   endif
#endif

    if (valid_ray)
    {
        bool valid_hit;
        bool go_through_thin = false;
        uint numIterations;
        float thickness  = Thickness  + roughness * 10.0;
#if SSRT_RT_FILL
        valid_hit = false;
        numIterations = 0;
        hit = screen_uv_space_ray_origin;
        [branch] if (!rtBeyond && !rtOwnSkip)  // (53p) Mirrors: an owned pixel with its own ray skips the march
#endif
        hit = SSRT_HierarchicalRaymarch(screen_uv_space_ray_origin,
                                            screen_space_ray_direction,
                                            is_mirror,
                                            screen_size,
                                            most_detailed_mip,
                                            roughness,
                                            thickness,
                                            HIZ_MAX_ITERATIONS,
                                            valid_hit, numIterations);

        world_space_hit  = ScreenSpaceToWorldSpace(hit, FrameBuffer::CameraViewProjInverse[eyeIndex]);
        world_space_ray  = world_space_hit - world_space_origin.xyz;
        world_ray_length = length(world_space_ray);
        // (audit #9) MUST be initialised. `occlusion` is an out parameter of
        // SSRT_ValidateHit, which is only reached on the true side of the ternary below;
        // it used to be dead code that valid_hit was always true so the variable was
        // always assigned. Now that misses genuinely skip the call, an uninitialised
        // read would feed garbage into `ao = lerp(1.0, occlusion, OcclusionStrength)`.
        // 1.0 = "no occlusion", matching what SSRT_ValidateHit returns for a hit
        // rejected outside the view frustum, so a miss falls back cleanly.
        float occlusion = 1.f;
        confidence       = valid_hit ? SSRT_ValidateHit(hit,
                                                      uv,
                                                      world_space_ray,
                                                      screen_size,
                                                      thickness,
                                                      eyeIndex,
                                                      occlusion
                                                      )
                                     : 0;
#if !defined(SSRT_SPECULAR)
        // (batch 1, item 2) Encode this sample's hit distance, here and not later: `confidence`
        // is overwritten twice further down -- the cubemap fallback sets it to 1 and the ambient
        // reinjection folds the back-face occlusion into it -- and what this test needs is the
        // raw "did the march stop on real screen-space geometry" answer.
        //
        // A positive validated confidence means there *is* geometry at world_ray_length, so the
        // correlation length of the light this sample carries is that distance. Zero means the
        // radiance is the fallback's and the default 1.0 stands; see its declaration.
        //
        // u = L / (L + refWorld) rather than a linear scale, for the reason recorded at
        // SSRT_HITT_REF_TEXELS: the correlation length spans four orders of magnitude across an
        // exterior and an 8-bit linear encoding saturates over most of the screen. The divisor
        // is >= refWorld > 0 for any non-negative L, so the divide needs no guard, and the
        // result is in [0, 1) for every finite L -- strictly below the 1.0 a genuine miss
        // writes, which is what keeps "no hit" distinguishable from "a very long hit".
        //
        // (guard, same discipline as G2/G4) The finiteness test is a bit test rather than
        // isfinite() for the reason recorded at isFiniteSafe, and it is not decoration:
        // world_ray_length comes out of a projection divide, and Inf / Inf is NaN, which a UNORM
        // store would resolve to an implementation-defined value -- most likely 0, i.e. the
        // *narrowest* kernel on a pixel we know nothing about. Falling back to the 1.0 default
        // keeps a broken reconstruction on the "leave the kernel alone" side.
        if (confidence > 0.0f && isFiniteSafe(world_ray_length))
            hit_norm = world_ray_length / (world_ray_length + hitDistRefWorld);
#endif
        float3 sampleColor = 0;
        if (confidence > 0.0f)
        {
            // float2 projUV;
            // ReprojectHit(MotionVectorTexture, hit, eyeIndex, projUV);

            // (46q) The colour source may be render-sized (SSRT/SSGI Buffers at Render Resolution: the specular pass's texColor):
            // the UV over the output size, rescaled to its own extent (x 1 exactly when it is output-sized: kMAIN, or the switch off).
            uint colorWidth, colorHeight;
            ScreenColorTextureMips.GetDimensions(colorWidth, colorHeight);
            const float2 colorScale = SharedData::BufferDim.xy / float2(max(colorWidth, 1u), max(colorHeight, 1u));
            sampleColor = ScreenColorTextureMips.SampleLevel(LinearSampler, hit.xy * FrameBuffer::DynamicResolutionParams1.xy * colorScale, 0).xyz;
            sampleColor = Color::IrradianceToLinear(sampleColor);
            // (guard G1) The radiance source is kMAIN, i.e. the accumulated output of every
            // other feature in the deferred chain. SSRT has no control over what lands
            // there, and a single non-finite texel produced anywhere upstream is otherwise
            // read verbatim into the GI signal and from there into the SVGF history, which
            // has no way of ever getting rid of it. Sanitise on the way in, at the same
            // point and in the same order as ScreenSpaceGI does for its own radiance
            // (radianceDisocc.cs.hlsl:139-140).
            //
            // Placed *after* IrradianceToLinear rather than before, so it also catches an
            // Inf manufactured by the gamma/linear transform itself out of a merely huge
            // finite input. On finite, in-range radiance both calls are the identity:
            // filterNaN's ISNAN test is false for any ordered value and filterInf's
            // exponent test is false for any value below the float32 infinity, so every
            // healthy pixel keeps its exact bit pattern.
            sampleColor = filterNaN(sampleColor);
            sampleColor = filterInf(sampleColor);
#if !defined(SSRT_SPECULAR)
            sampleColor *= SharedData::ssrtSettings.DiffuseMult;
#else
            sampleColor *= SharedData::ssrtSettings.SpecularMult;
            hit_distance = world_ray_length;
#endif
        }
#if defined(SSRT_SPECULAR)
        // (53p) Reflection Owner: an SSR hit with no cubemap fallback below leaves the rest empty (the composite then uses the hit alone).
        if (confidence > 0.0f)
            ownerMix = lerp(ReflectionOwner::kNone, ReflectionOwner::kSSRT, saturate(confidence));
#endif
        // NdotV is the cosine between the surface normal and the direction *towards the
        // camera*. view_space_ray is the view-space surface position, i.e. camera->surface
        // (see :758), so its normalized form points away from the camera and the previous
        // dot(normalize(view_space_ray), N) was <= 0 for every visible surface - saturate
        // pinned it to 0 and GetSpecularOcclusionFromAmbientOcclusion below always saw a
        // fully grazing view. Negate the pre-bias ray direction (:787) to get the
        // surface->camera vector; the result now lands in (0, 1] as intended.
        const float NdotV = saturate(dot(-view_space_ray_direction, view_space_surface_normal));
#if defined(DYNAMIC_CUBEMAPS) && !defined(SSRT_SPECULAR)
        // (batch 8, cubemap fill) The (radiance, weight) pair the beta fill contributes. It has to
        // live out here because the two halves of it are produced and spent in different blocks:
        // the cubemap estimate is only built inside the fallback block below, and the weight can
        // only be applied after the ambient-reinjection block further down has finished deciding
        // what the reported confidence is.
        //
        // Both stay at zero unless the fallback block actually ran *and* beta is non-zero, and
        // that coupling is the point rather than tidiness: the block is skipped for any ray that
        // already reports confidence >= 0.999, and a weight applied without a colour to go with it
        // would take vanilla ambient away and put nothing in its place.
        float3 ambientFillColor = 0.0;
        float ambientFillBlend = 0.0;
#endif
#if defined(DYNAMIC_CUBEMAPS)
#   if SSRT_RT_FILL
        if (UseDynamicCubemapsAsFallback != 0 && (confidence < 0.999f || rtOwn))  // (53p) Mirrors: RT owns it whatever SSR found
#   else
        if (UseDynamicCubemapsAsFallback != 0 && (confidence < 0.999f))
#   endif
        {
#   if defined(SSRT_SPECULAR)            
            const uint sampleMip = 0;
#   else
            const uint sampleMip = 2;
#   endif
            float directionalAmbientLuminance = Color::RGBToLuminance(max(0.0, mul(SharedData::DirectionalAmbient, float4(world_space_reflected_direction, 1.0)))) * Color::ReflectionNormalisationScale;
            float envLuminance;
            // Fallback to dynamic cubemaps
            float3 envColor = EnvReflectionsTexture.SampleLevel(LinearSampler, world_space_reflected_direction, sampleMip);
#	if defined(SKYLIGHTING)
            if (!SharedData::InInterior)
            {
                float3 positionMS = positionWS.xyz;

                sh2 skylighting = Skylighting::sample(SharedData::skylightingSettings, SkylightingProbeArray, stbn_vec3_2Dx1D_128x128x64, SSRT_NOISE_COORDS, positionMS.xyz, world_space_reflected_direction);
                // (guard G6) max(0, z) makes the argument the zero vector whenever the
                // surface normal points away from +Z *and* has no xy component -- a
                // downward-facing horizontal surface, i.e. the underside of any overhang,
                // plus every pixel whose normal G-buffer texel is cleared or garbage.
                // normalize(0) is 0/0 = NaN in all three components, and this vector feeds
                // the skylighting cosine lobe, so the NaN reaches envColor, sampleColor and
                // the SVGF history.
                //
                // 1e-6 instead of 0 is below the resolution of the quantity it feeds: for
                // any nonzero xy the renormalised z becomes 1e-6 (was exactly 0) and the xy
                // pair is scaled by 1/sqrt(1 + 1e-12), a relative change of 5e-13 that is
                // four orders of magnitude under the float32 epsilon and therefore rounds
                // to the identical bit pattern. SphericalHarmonics::EvaluateCosineLobe is
                // linear in z, so the SH coefficient moves by ~1e-6 of its own scale.
                float3 skylightingNormal = normalize(float3(world_space_normal.xy, max(1e-6, world_space_normal.z)));
                float skylightingDiffuse = SphericalHarmonics::FuncProductIntegral(skylighting, SphericalHarmonics::EvaluateCosineLobe(skylightingNormal)) / Math::PI;
                skylightingDiffuse = saturate(skylightingDiffuse);

                skylightingDiffuse = lerp(1.0, skylightingDiffuse, Skylighting::getFadeOutFactor(positionMS.xyz));

                skylightingDiffuse *= 1.0 + saturate(world_space_normal.z) * (1.0 - SharedData::skylightingSettings.MinDiffuseVisibility);

                skylightingDiffuse = Skylighting::mixDiffuse(SharedData::skylightingSettings, skylightingDiffuse);
#       if defined(SSRT_SPECULAR)
                skylightingDiffuse = GetSpecularOcclusionFromAmbientOcclusion(NdotV, skylightingDiffuse, roughness);
#       endif
                float3 envNoSkyColor = EnvTexture.SampleLevel(LinearSampler, world_space_reflected_direction, sampleMip);
                float3 envSkyColor = envColor;
                float3 skyColor = max(envSkyColor - envNoSkyColor, 0);
                envLuminance = Color::RGBToLuminance(EnvTexture.SampleLevel(LinearSampler, world_space_reflected_direction, 15));
                envColor = lerp(envNoSkyColor, envNoSkyColor * SSRT_CubemapNormalizationRatio(directionalAmbientLuminance, envLuminance), CubemapNormalization);  // (guard G7)
                envColor += skyColor * skylightingDiffuse;
            } else {
                envLuminance = Color::RGBToLuminance(EnvReflectionsTexture.SampleLevel(LinearSampler, world_space_reflected_direction, 15));
                envColor = lerp(envColor, envColor * SSRT_CubemapNormalizationRatio(directionalAmbientLuminance, envLuminance), CubemapNormalization);  // (guard G7)
            }
#   else
            envLuminance = Color::RGBToLuminance(EnvReflectionsTexture.SampleLevel(LinearSampler, world_space_reflected_direction, 15).xyz);
            envColor = lerp(envColor, envColor * SSRT_CubemapNormalizationRatio(directionalAmbientLuminance, envLuminance), CubemapNormalization);  // (guard G7)
#   endif
            envColor = Color::IrradianceToLinear(envColor);
#   if defined(SSGI) && !defined(SSRT_SPECULAR)
            // (contact noise) THE FIX. Near-field hits stop voting, and Screen Space GI's
            // deterministic contact pass takes over the range they used to own.
            //
            // What the vote actually is. SSRT_ValidateHit leaves `occlusion` at 1 on every path but
            // one: a hit taken from behind sets `occlusion = 1 - confidence`, and `confidence` is the
            // *thickness* confidence, which is ~1 for any clean intersection at any range. So a
            // back-face hit is not a graded occlusion measurement, it is a switch: one ray reports
            // ~0 and `MultiBounceAO(albedo, ~0)` multiplies this ray's whole cubemap ambient to
            // black, while a ray that missed reports 1 and keeps all of it. With DIFFUSE_SPP = 2 the
            // pixel's ambient therefore resolves to one of {0, half, full}, and the ray directions
            // are reseeded from SharedData::FrameCount every frame (SampleRandomVector2DBaked), so
            // which one it lands on is redrawn 60 times a second. That is the flicker: a
            // full-amplitude three-level vote on a quantity that is geometrically smooth.
            //
            // Why the near field is where it hurts. Back-face hits need thin or tightly-folded
            // geometry to be common -- hair strands, foliage, cloth against skin -- and the sign
            // test `dot(hit_normal, ray_direction) > 0` is closest to its own boundary exactly
            // there, so the two rays of a contact pixel routinely land on opposite sides of it.
            //
            // Why softening the test instead would not work. The vote is a two-sample estimate of a
            // smooth visibility field; its quantisation error is +-1/2 by construction, whatever
            // shape the payload has. Reducing the payload's amplitude reduces the flicker without
            // removing it, and it removes the contact darkening along with it -- the darkening and
            // the flicker are the same number. The estimator has to stop being stochastic.
            //
            // What replaces it, and where it enters. SSGI's contact AO pass: ten depth taps on a
            // golden-angle spiral at its Contact Radius, cosine-weighted with a quadratic range
            // falloff, temporally accumulated over eight frames behind a current-frame neighbourhood
            // fence. It reaches this expression through `SsgiAoTexture` a few lines below -- the same
            // multiply that has always applied SSGI's occlusion here -- so there is nothing to
            // evaluate on this path and no per-ray or per-pixel cost at all. Deterministic frame to
            // frame, and readable without a denoiser or an upscaler behind it, which the vote was
            // not, and which is why turning SVGF's own smoothing up cannot fix this.
            //
            // Why the darkening comes out at least as strong, not weaker. The vote only darkened the
            // rays that happened to hit a back face; a ray that missed kept the *full* ambient even
            // in a tight crease. The kernel applies to the pixel, so every ray of a contact pixel is
            // attenuated, and at tight contact it reaches full occlusion at strength 1 by its own
            // calibration. Hair pressed against a face gets the same depth of shadow it had on its
            // darkest frames, on every frame.
            //
            // Why this cannot double-count.
            //  * Against the vote: the vote is suppressed for exactly the hits inside the kernel's
            //    radius, and the kernel's falloff is exactly zero at and beyond that radius. The two
            //    partition the range rather than overlapping it. Hits beyond the radius keep voting
            //    unchanged -- a ray that went behind a wall two metres away is still evidence, and
            //    it is not what was reported.
            //  * Against the traced radiance: the AO built here multiplies `envColor` only, before
            //    the `lerp(envColor, sampleColor, confidence)` below. A ray that found nearby geometry
            //    already returns that geometry's light instead of the environment's, so darkening it
            //    too would count the occlusion twice.
            //  * Against the other consumers of the contact term: there is now exactly one
            //    evaluation of it in the pipeline and every consumer reads the same texel, so
            //    `ao *= 1 - SsgiAo` below applies it once here whatever else the frame is doing.
            //
            // The radius comes from the pass's own setting, so there is one contact radius in the
            // system and the handover cannot drift out of alignment with the kernel's falloff.
            // Converted to the game units `world_ray_length` is in.
            //
            // The suppression is conditioned on that pass actually running: handing the near field to
            // a term that does not exist would leave that range shaded by nothing at all, which would
            // be strictly worse than the flicker. SsgiContactAoActive is 0 whenever Screen Space GI is
            // absent, disabled, or has its contact pass switched off, and the vote comes straight back
            // -- an SSRT-only or SSGI-off install therefore keeps P2.1 behaviour exactly rather than
            // losing the darkening and keeping the noise.
            //
            // Gated on `defined(SSGI)` rather than on the cbuffer flag alone because without SSGI
            // there is no AO texture to carry the replacement in the first place; with SSGI absent
            // this whole island compiles to the `#else` line, byte for byte what it was before.
            //
            // `!defined(SSRT_SPECULAR)` is inherited from the gate this replaced, deliberately. The
            // specular permutation does pick up the contact term -- its own `ao *= 1 - SsgiAo`
            // below is the same line -- but its `occlusion` vote is a *one*-sample estimate that
            // then goes through GetSpecularOcclusionFromAmbientOcclusion, and the handover radius
            // was never calibrated against that. Suppressing the vote there is a separate,
            // look-changing decision about the specular path, not part of moving the kernel.
            const float contactRange = max(SharedData::ssrtSettings.SsgiContactRadius, 0.1) / GAME_UNIT_TO_CM;
            const bool handOverNearField = SharedData::ssrtSettings.SsgiContactAoActive != 0 && world_ray_length < contactRange;
            const float voteOcclusion = handOverNearField ? 1.0 : occlusion;
            float ao = lerp(1.0, voteOcclusion, OcclusionStrength);
#   else
            float ao = lerp(1.0, occlusion, OcclusionStrength);
#   endif
#   if defined(SSGI)
            // (batch 12) SSGI's AO target is full resolution; sampled at the representative
            // subpixel, like the normal and albedo G-buffers.
            ao *= 1 - saturate(SsgiAoTexture[SSRT_GBUFFER_COORDS].x);
#   endif
#   if defined(SSRT_SPECULAR)
            ao = GetSpecularOcclusionFromAmbientOcclusion(NdotV, ao, roughness);
#       if defined(SSRT_MISS_SPECOCC)
            // (54o) The composite's specular occlusion for the cubemap part: the reflection cone's share inside the RTAO visibility cone,
            // the scalar term above where the direction is not trusted (RTSpecOcc::Occlusion), visibility = the final AO it uses.
            [branch] if (RTSpecOccOn != 0u)
                ao = RTSpecOcc::Occlusion(RTSpecOccTexture[SSRT_GBUFFER_COORDS], 1 - saturate(SsgiAoTexture[SSRT_GBUFFER_COORDS].x), ao, world_space_normal,
                    world_space_reflected_direction, roughness, RTSpecOccStrength);
#       endif
            envColor *= ao;
            float3 ownerEnv = ReflectionOwner::kCube;  // (53p) Reflection Owner: who supplies envColor
#       if SSRT_RT_FILL
            float3 rtOwnColor = 0.0;  // (53p) Mirrors: applied over SSR's result below
            float rtOwnWeight = 0.0;
            float3 rtOwnOwner = ReflectionOwner::kCube;
            {
                // (48d) The gap fill: the ray's colour replaces the cubemap guess by its weight (SSR's own hits keep their confidence on top).
                float3 rtColor;
                uint rtUse;
                float rtHitDistance;
                float rtWeight;
                float rtNormHit = 1.0;  // (53h) the stable normalised hit distance (RT Smoothing's, else from the resolve's distance)
                [branch] if ((RTFlags & kRTFillMissMask) && confidence < 0.9 && roughness < RTRoughEnd)
                    RTMissMask[coords.xy] = 1u;  // (53k) next frame's rays are wanted around here
                [branch] if (RTResolve & kRTResolveSmooth)
                {
                    // (53h) RT Smoothing: ssrt_rt_smooth.hlsl's pass A (spatial) + pass B (temporal) result of this pixel.
                    const float4 smoothed = RTSmoothColor[coords.xy];
                    const uint aux = RTSmoothAux[coords.xy].x;
                    rtColor = filterInf(filterNaN(max(smoothed.rgb, 0.0)));
                    rtWeight = saturate(smoothed.a);
                    rtHitDistance = f16tof32(aux & 0xFFFFu);
                    rtNormHit = float(aux >> 16) / 65535.0;
                    rtUse = 6u;
                }
                else
                {
                    float rtHitShare;
                    rtWeight = SSRT_RTResolveMarch(coords.xy, positionWS.xyz, world_space_normal, roughness, screen_size, eyeIndex, Color::RGBToLuminance(envColor), rtColor,
                        rtUse, rtHitDistance, rtHitShare);  // (53f) (53h)
                    [branch] if (SSRT_RTNoAnswer(coords.xy))
                        SSRT_RTNaCount(rtWeight > 0.0);  // (U1-3) filled by the band resolve, or SSR + cubemap
                    [branch] if (RTResolve & kRTResolveStableDist)
                        rtNormHit = lerp(1.0, rtHitDistance > 0.0 ? REBLUR_FrontEnd_GetNormHitDist(rtHitDistance, SSRT_NRDViewZ(depth), SSRT_NRDHitDistParams(), nrdFrontEndRoughness) : 1.0,
                            rtHitShare);
                }
                [branch] if (rtWeight > 0.0)
                {
                    [flatten] if (rtOwn)
                    {
                        rtOwnColor = rtColor;  // (53p) Mirrors: over SSR's hit too (below), not only over the cubemap guess
                        rtOwnWeight = rtWeight;
                        rtOwnOwner = SSRT_OwnerOfUse(rtUse);
                    }
                    else
                    {
                        envColor = lerp(envColor, rtColor, rtWeight);
                        ownerEnv = lerp(ownerEnv, SSRT_OwnerOfUse(rtUse), rtWeight);
                    }
                    // REBLUR's hit distance: the ray's real one where it carries the pixel (SSR found nothing, the ray hit something).
                    // (53h) Stable Hit Distance for NRD: REBLUR gets lerp(SSR's, the stable normalised distance, rtWeight) (below); the R32 guide
                    // (DLSS-RR) keeps the 53g switch with the (smoothed) distance.
                    [branch] if ((RTFlags & kRTFillHitDistance) && (RTResolve & kRTResolveStableDist) && (confidence <= 0.0 || rtOwn))
                    {
                        rtNormBlend = rtWeight;
                        rtNormValue = rtNormHit;
                        if (rtHitDistance > 0.0 && rtWeight >= 0.5)
                            rtGuideDistance = rtHitDistance;
                    }
                    else if ((RTFlags & kRTFillHitDistance) && (confidence <= 0.0 || rtOwn) && rtHitDistance > 0.0 && rtWeight >= 0.5)
                        hit_distance = rtHitDistance;
                    const float3 useColor = rtUse == 1u ? float3(0.1, 0.95, 0.2) : (rtUse == 2u || rtUse == 7u ? float3(0.1, 0.9, 0.95) : (rtUse == 3u ? float3(1.0, 0.55, 0.1) : (rtUse == 5u ? float3(1.0, 0.95, 0.35) : (rtUse == 6u ? float3(0.85, 0.45, 1.0) : float3(0.2, 0.4, 1.0)))));  // (48g) 5 = material: pale yellow; (53h) 6 = RT Smoothing: lilac
                    rtDebug = float4(useColor, 0.2 + 0.6 * rtWeight * (1.0 - (rtOwn ? 0.0 : confidence)));
                }
            }
#       endif
            sampleColor.xyz = lerp(envColor, sampleColor.xyz, confidence);
#       if SSRT_RT_FILL
            sampleColor.xyz = lerp(sampleColor.xyz, rtOwnColor, rtOwnWeight);  // (53p) Mirrors: the RT colour owns the pixel by its weight
            ownerMix = lerp(lerp(ownerEnv, ReflectionOwner::kSSRT, saturate(confidence)), rtOwnOwner, rtOwnWeight);
#       else
            ownerMix = lerp(ownerEnv, ReflectionOwner::kSSRT, saturate(confidence));
#       endif
            confidence = 1;
#   else
            // (batch 8, cubemap fill) The fork between the legacy fallback and the beta fill.
            //
            // Gated on beta rather than on AmbientReinjection so that the *literal* zero used by
            // the bit-identity harness collapses the whole `if` to its else side: at
            // CubemapFillBlend == 0 what fxc sees is textually the sequence this block always
            // was. C++ only ever sends a non-zero beta while reinjection is on, so gating on the
            // one value covers both conditions (see the cbuffer declaration).
            //
            // WHY THE FILL'S OCCLUSION IS NOT THE FALLBACK'S `ao`. The fallback multiplies the
            // per-ray back-face vote into the environment colour, because in that mode the vote
            // is the *only* way the geometry can darken the pixel. Under reinjection the vote is
            // already spent as coverage a few lines below -- `confidence += (1 - occlusion) *
            // OcclusionStrength` -- with zero radiance attached to it, which is the same
            // darkening expressed as a weight instead of a multiplier. Multiplying it in here as
            // well would count one piece of evidence twice, and quadratically: at
            // OcclusionStrength 1 a back-face ray would contribute weight (1 - 1) = 0 *and* a
            // colour multiplied by MultiBounceAO(albedo, 0). So the fill carries SSGI's occlusion
            // only, and the vote reaches the frame exactly once, as coverage.
            //
            // The re-read of SsgiAoTexture is the same texel `ao` already sampled; fxc common-
            // subexpressions the two loads, and at beta == 0 this side does not exist at all.
            [branch] if (CubemapFillBlend > 0.0) {
                float fillAo = 1.0;
#       if defined(SSGI)
                fillAo = 1 - saturate(SsgiAoTexture[SSRT_GBUFFER_COORDS].x);
#       endif
                ambientFillColor = envColor * Color::MultiBounceAO(albedo, fillAo);
                ambientFillBlend = CubemapFillBlend;
            } else {
                float3 multiBounceAO = Color::MultiBounceAO(albedo, ao);
                envColor *= multiBounceAO;
                sampleColor.xyz = lerp(envColor, sampleColor.xyz, confidence);
                confidence = 1;
            }
#   endif
        }
#endif

#if !defined(SSRT_SPECULAR)
        // (ambient reinjection) Turn this sample into a matched (radiance, coverage) pair, so
        // that the composite can spend the *rest* of the hemisphere on the vanilla ambient
        // without counting any direction twice.
        //
        // Two things change, and only in this mode:
        //
        //  * The radiance is weighted by the confidence that produced it. Without reinjection
        //    the estimator is deliberately indicator-weighted -- any hit that clears the
        //    validation threshold contributes its *full* radiance while reporting only its
        //    partial confidence -- which is harmless when the miss fraction is filled by the
        //    cubemap fallback (that path does its own `lerp(envColor, sampleColor, confidence)`
        //    and then reports confidence 1). Here .w is the weight the composite subtracts
        //    ambient with, so radiance and weight have to be the same weight or a soft hit
        //    adds more light than the ambient it displaces.
        //
        //  * A back-face hit counts towards the coverage. SSRT_ValidateHit returns confidence 0
        //    for a ray that hit geometry from behind but reports `occlusion = 1 - confidence`,
        //    i.e. it is the one rejection path that carries positive evidence: the ray did run
        //    into something, we simply have no screen-space radiance for its far side. Folding
        //    that evidence back in as coverage with zero radiance is what keeps the contact and
        //    corner darkening the cubemap fallback used to supply through `MultiBounceAO(albedo,
        //    ao)` -- without it a blocked direction would fall back to *full* ambient, which is
        //    the exact opposite of what the geometry says. OcclusionStrength keeps its meaning:
        //    it is the fraction of that evidence that is allowed to darken the pixel, matching
        //    the `ao = lerp(1.0, occlusion, OcclusionStrength)` the fallback path applies.
        //
        // SSGI's ambient occlusion is deliberately *not* folded in here even though the fallback
        // path multiplies it in: DeferredCompositeCS already shapes the re-added ambient with
        // Color::MultiBounceAO of the same SSGI AO, so doing it here as well would apply it
        // twice.
        [branch] if (SharedData::ssrtSettings.AmbientReinjection != 0) {
            sampleColor *= confidence;
            confidence = saturate(confidence + (1.0 - occlusion) * OcclusionStrength);
#   if defined(DYNAMIC_CUBEMAPS)
            // (batch 8, cubemap fill) Spend the beta fill, and spend it *here* -- after the line
            // above has settled what fraction of the hemisphere this sample claims to have
            // answered, because the fill is defined on the fraction it did not.
            //
            // THE ALGEBRA, and why the composite needs no change. Write c for the validated
            // confidence, o for the occlusion out-parameter, S for OcclusionStrength, L for the
            // traced radiance and F for `ambientFillColor`. The two lines above report
            //
            //     radiance   = c * L
            //     confidence = c_rep = saturate(c + (1 - o) * S)
            //
            // and DeferredCompositeCS turns that into `out = direct + (1 - c_rep) * A + c * L`
            // with A the vanilla ambient. So (1 - c_rep) is exactly the weight A is carrying, and
            // it is that weight -- not (1 - c) -- that beta has to split. Reporting
            //
            //     radiance   = c * L + w * F,   w = (1 - c_rep) * beta
            //     confidence = c_rep + w
            //
            // makes the composite's own subtraction produce
            //
            //     out = direct + (1 - c_rep - w) * A + c * L + w * F
            //         = direct + c * L + (1 - c_rep) * ((1 - beta) * A + beta * F)
            //         = direct + c * L + (1 - c_rep) * lerp(A, F, beta)
            //
            // i.e. the target formula, with the fill weights still summing to exactly the
            // unresolved fraction. That is what keeps this from reintroducing the asymmetry the
            // ambient-coupling audit is about: the removal and every one of its replacements are
            // still one partition of one hemisphere, per pixel, from one estimator.
            //
            // Splitting (1 - c_rep) rather than (1 - c) is forced, not chosen. Beta applied to
            // (1 - c) would leave A weighted by (1 - c_rep - beta * (1 - c)), which goes negative
            // wherever the back-face vote fired, and a negative ambient weight is not a slightly
            // wrong look -- it is light created out of nothing (or clamped, and then the weights
            // no longer sum to one). The visible consequence is that beta = 1 is a shade darker
            // than the legacy fallback on back-face-heavy geometry, which is the correct
            // direction: that evidence is being honoured once instead of not at all.
            [branch] if (ambientFillBlend > 0.0) {
                const float fillWeight = (1.0 - confidence) * ambientFillBlend;
                sampleColor += ambientFillColor * fillWeight;
                confidence = saturate(confidence + fillWeight);
            }
#   endif
        }
#endif

#if SSRT_USE_SAMPLE_LDS
        samples[SSRT_SAMPLE_SLOT][sample_id] = float4(sampleColor, confidence);
        hitNorms[SSRT_SAMPLE_SLOT][sample_id] = hit_norm;  // (batch 1, item 2)
#else
        localSample = float4(sampleColor, confidence);
#endif

    }
#if SSRT_USE_SAMPLE_LDS
    // Publish this z slice's sample to the other slices of the same pixel before the
    // z == 0 lane sums them. Only reachable when SAMPLES_PER_PIXEL > 1 actually needs
    // cross-slice sharing; the specular and SHARC-update permutations skip both the
    // LDS round trip and this barrier (audit P4).
    GroupMemoryBarrierWithGroupSync();
#endif

#if defined(SSRT_SPECULAR)
    outColor = SSRT_SanitiseRadianceOutput(localSample);  // (guard G2)
    [branch] if (all(coords.xy < screen_size))
        ReflectOwner[coords.xy] = float4(ownerMix, 1.0);  // (53p) Reflection Owner (null UAV unless the view is shown)
    // (batch 11, item A) Written on both paths and unchanged: this is the R32_FLOAT surface
    // Upscaling.cpp hands DLSS-RR as its specular hit-distance guide, so it is not the pack
    // pass's private input and cannot be traded away for the packed layout.
#   if SSRT_RT_FILL
    SSRTHitDistanceOutput[coords.xy] = rtGuideDistance > 0.0 ? rtGuideDistance : hit_distance;  // (53h)
#   else
    SSRTHitDistanceOutput[coords.xy] = hit_distance;
#   endif
#   if SSRT_RT_FILL
    [branch] if ((RTFlags & kRTFillDebug) && all(coords.xy < screen_size))
        RTUseDebug[coords.xy] = rtDebug;  // (48d) "RT Reflection Use"; transparent where nothing of the ray was used
#   endif
    if (NRDFrontEndPack != 0) {
        // The retired pack pass read hit_distance back out of the R32_FLOAT surface above --
        // an exact round trip, so no re-quantisation is owed here, unlike the diffuse case.
        // 65536 is the ray march's "no hit" sentinel, which GetNormHitDist saturates to 1.
        const float nrdViewZ = SSRT_NRDViewZ(depth);
#   if SSRT_RT_FILL
        const float normHitDist = lerp(REBLUR_FrontEnd_GetNormHitDist(
            hit_distance, nrdViewZ, SSRT_NRDHitDistParams(), nrdFrontEndRoughness), rtNormValue, rtNormBlend);  // (53h)
#   else
        const float normHitDist = REBLUR_FrontEnd_GetNormHitDist(
            hit_distance, nrdViewZ, SSRT_NRDHitDistParams(), nrdFrontEndRoughness);
#   endif
        SSRColorOutput[coords.xy] = REBLUR_FrontEnd_PackRadianceAndNormHitDist(
            SSRT_Fp16RoundTrip3(outColor.rgb), normHitDist, true);
    } else {
        SSRColorOutput[coords.xy] = outColor;
    }
#else

    if (sample_id == 0) {
        outColor = 0.f;
        // (batch 1, item 2) Averaged alongside the radiance and the confidence, in the same
        // loop and across the same barrier.
        //
        // The *encoded* value is what gets averaged, not the raw distance, and that ordering is
        // the whole reason the encoding exists. Its consumer is linear in this number -- the
        // a-trous window's exponent is beta = strength * (1 - value) -- so averaging the encoded
        // samples computes E[f(L)], which is the mean kernel width the pixel's own rays call
        // for. Averaging raw distances first and encoding afterwards would compute f(E[L]), and
        // those are not the same thing at all where it matters: one ray hitting a wall 20 units
        // away while the other misses gives (0.06 + 1.00) / 2 = 0.53, "half the light is
        // contact, half is sky, so use half the kernel", where the raw mean of 20 and the miss
        // sentinel is dominated by the sentinel and reports the full kernel.
        float hitNormSum = 0.f;
        for (int i = 0; i < SAMPLES_PER_PIXEL; ++i) {
            outColor.xyz += samples[SSRT_SAMPLE_SLOT][i].xyz;
            outColor.w += samples[SSRT_SAMPLE_SLOT][i].w;
            hitNormSum += hitNorms[SSRT_SAMPLE_SLOT][i];
        }
        outColor.xyz /= SAMPLES_PER_PIXEL;
        outColor.w = saturate(outColor.w / SAMPLES_PER_PIXEL);
        // (guard G2) After the average, not before: a single poisoned SPP slot turns the
        // whole sum non-finite, so the useful place to cut is the resolved value.
        outColor = SSRT_SanitiseRadianceOutput(outColor);
        // (batch 36f) Distance limit fade. Radiance (.xyz, already confidence-weighted: the C++
        // side only enables the limit on this chain under ambient reinjection) and confidence
        // (.w) are scaled by the *same* weight, so the traced light added and the vanilla ambient
        // removed stay one matched pair all the way to DeferredCompositeCS (hard constraint 5),
        // and both reach 0 smoothly at the limit. The weight is a function of this pixel's own
        // depth, so it adds nothing from another frame; the confidence still goes through the
        // low-resolution filter downstream like any other.
        [branch] if (DistanceCapEnd > 0.0f)
            outColor *= SSRT_DistanceFade(SSRT_NRDViewZ(depth), DistanceCapStart, DistanceCapEnd);
        // (batch 11, item A) The encoded hit distance, hoisted out of the store below because
        // the packed path needs the same number.
        const float hitNormMean = saturate(hitNormSum / SAMPLES_PER_PIXEL);
        if (NRDFrontEndPack != 0) {
            // Every line here is the retired ssrt_nrd_pack.hlsl, moved. The reciprocal
            // texel-space encoding is decoded back to world units through the *pack's* own
            // texel-footprint construction, not through hitDistTexelWorld above: the two are
            // different expressions (this one takes viewZ from the depth buffer and the render
            // width un-truncated, where the encode side used view_space_ray.z and the truncated
            // screen_size), and reproducing the consumer's arithmetic rather than the producer's
            // is what keeps the result bit-identical to what REBLUR was fed before.
            const float u = SSRT_Unorm8RoundTrip(hitNormMean);
            const float tTexels = SSRT_HITT_REF_TEXELS * u / max(1.0 - u, 1e-4);
            const float nrdViewZ = SSRT_NRDViewZ(depth);
            const float nrdRenderWidth = SharedData::BufferDim.x * FrameBuffer::DynamicResolutionParams1.x;
            // viewZ is clamped before the footprint multiply: a sky pixel carries the 3.4e38
            // sentinel, and 2 * 3.4e38 overflows to +inf, which a u = 0 texel would then turn
            // into 0 * inf = NaN. 1e7 game units is far beyond the denoising range, so the clamp
            // changes nothing for any pixel REBLUR actually reads.
            const float nrdTexelWorld = min(abs(nrdViewZ), 1e7) * 2.0 /
                                        max(abs(FrameBuffer::CameraProj[0][0][0]) * nrdRenderWidth, 1e-6);
            const float normHitDist = REBLUR_FrontEnd_GetNormHitDist(
                tTexels * nrdTexelWorld, nrdViewZ, SSRT_NRDHitDistParams(), 1.0);
            SSRColorOutput[coords.xy] = REBLUR_FrontEnd_PackRadianceAndNormHitDist(
                SSRT_Fp16RoundTrip3(outColor.xyz), normHitDist, true);
        } else {
            SSRColorOutput[coords.xy] = outColor;
        }
        // (ambient reinjection) The same value SSRColorOutput.w carries, on a surface the
        // denoiser does not touch. Written unconditionally -- including the plain 0 a
        // far-plane or out-of-bounds lane resolves to, so the surface stays deterministic
        // for every texel the dispatch covers and a sky pixel keeps its full vanilla
        // ambient. Already saturated above and sanitised by G2, so the UNORM store cannot
        // see a NaN.
        SSRTConfidenceOutput[coords.xy] = outColor.w;
        // (batch 1, item 2) Written unconditionally, sky and out-of-bounds lanes included, so
        // the surface is deterministic for every texel the dispatch covers -- those lanes
        // resolve to the 1.0 default, which the denoiser never reads because it early-outs on
        // the far plane. The value is already in [0, 1] by construction (every contributing
        // sample was saturated), so the UNORM store cannot clip and cannot see a NaN.
        // (batch 11, item A) Still written on the packed path, and deliberately so. It costs one
        // byte per texel, it is what the Buffer Viewer shows for this surface, and it is the one
        // thing that keeps the entry honest rather than displaying whatever the last SVGF frame
        // left there. hitNormMean is the value the store always carried, hoisted above.
        SSRTDiffuseHitDistanceOutput[coords.xy] = hitNormMean;
    }
#endif
}
#endif  // !SSRT_RT_SMOOTH
