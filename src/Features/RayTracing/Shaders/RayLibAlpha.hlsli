// (S1.3 C1, specs\spec-s13.md section 2.2 / 3) RayLib's alpha test: the one cut-out test of every RT kernel (before S1.3: five copies of
// AlphaBlocks with four LOD rules, two of AlphaCoverage). A candidate triangle of an alpha-tested record blocks when the alpha of its
// texture at the hit (times the material's alpha scale and the vertex alpha) passes the record's threshold, as the game's Lighting shader
// decides it. The per-kernel differences are compile-time parameters (pure move: each kernel's rule is reproduced exactly; unifying them is
// a later rule package, spec section 9):
//   RL_ALPHA_FINE_MIPS     optional bool expression (the sun's kFlagAlphaFootprint): with it the texel floor is RL_ALPHA_MIN_TEXELS_FINE
//                          else RL_ALPHA_MIN_TEXELS, the 256x256 copy layers sample mip 0 (else the footprint mip, at most 2) and the threshold
//                          eases with the mip (x saturate(1 - 0.06 lod))
//   RL_ALPHA_MIN_TEXELS    optional: never a mip coarser than this many texels across (absent: no floor, the footprint mip down to the last)
//   RL_ALPHA_UNREAD        optional statement run where the record cannot be read (no triangle record, non-finite texcoord): such a
//                          candidate blocks; the statement tells Visibility.hlsli (g_alphaUnread)
//   RL_ALPHA_DBG(a, thr)   optional debug hook (DebugTools.hlsli DBG_ALPHA)
//   RL_ALPHA_COVERAGE      define to also emit RL_AlphaCoverage (the coverage value, for Visibility.hlsli's partial-transmission rules)
//   RL_ALPHA_SKIP_COPIES   define in the binary consumers (AO, fog, reflections; spec-r3-r5 section 1.5): a moded hair record's dropped draw copy
//                          (Flags bit 3 with a mode in bits 4 - 5) and a duplicate sheet (sheet state 2, the top byte of the triangle's last
//                          texcoord word) never block: the kept copy and the first sheet are the same triangles. Old records (mode 0) are untouched.
// The includer declares AlphaInfo, AlphaInfos, AlphaUVs, AlphaLayers, AlphaTextures, AlphaSampler, kAlphaFallbackBit and
// kAlphaTextureWorld (same names in every kernel, kernel-specific registers) before including this file.

float2 UnpackTexcoord(uint packed)
{
	return f16tof32(uint2(packed & 0xFFFFu, packed >> 16));
}

#if !defined(RL_ALPHA_UNREAD)
#	define RL_ALPHA_UNREAD
#endif
#if !defined(RL_ALPHA_DBG)
#	define RL_ALPHA_DBG(a, thr)
#endif

// ---- (R7, specs\spec-r6-r8.md 3.1 / 3.2) The record-carried rule of "New Rules: Foliage and Fur". AlphaInfo.Flags bit 7 (spec-r3-r5 1.2's spare
// bit; set by Backend::ApplyAlphaRules only while the family runs, so 0 = the old arm exactly):
//   world record (no kAlphaFlagCharacter): the raster's own test. Alpha x material alpha x vertex alpha >= the shape's threshold (Lighting.hlsl:
//     alpha - AlphaTestRef < 0 discards), at mip log2(footprint x texels per unit): the record's texel density (bits 24 - 31, 1/8 log2 steps;
//     0 = unknown: kAlphaTextureWorld per texture), no texel floor, no threshold easing. Ray cones / texture LOD from the footprint: Akenine-Moller
//     et al., Ray Tracing Gems ch. 20 (2019), JCGT 10(1) 2021; the binary any-hit test at the raster threshold is DXR's alpha-tested shadow ray
//     (UE / Frostbite alpha-masked shadow rays use the material's own mask and clip value).
//   character record: a fur shell (Backend fur groups): bit 3 = never blocks (an outer shell, or every shell over a body), bit 6 = solid (the
//     innermost shell where no body lies under it).
// The 64-test limit of these records is RayLibTrace.inl's (RL_R7_LIMIT); a ray that reaches it is blocked and counted (g_rlR7Limit).
static const uint kRLAlphaR7 = 128u;
static const uint kRLAlphaR7Character = 4u;  // Backend kAlphaFlagCharacter
static const uint kRLAlphaR7Skip = 8u;       // with kRLAlphaR7 on a character record: a fur shell that never blocks
static const uint kRLAlphaR7Solid = 64u;     // with kRLAlphaR7 on a character record: the innermost fur shell, solid
#define RL_R7_LIMIT 64u                      // (spec-r6-r8 3.1, Q7) binary tests per ray for these records
// (R7 step 2, replay finding) The mip of the binary test. The spec's log2(footprint x texels per unit) prefilters the mask and then thresholds it:
// a lattice or leaf atlas averaged over many texels passes or fails as a whole, so the pixel's average over its rays no longer equals the covered
// share (the bias of mipmapped alpha tests: Wyman and McGuire, Hashed Alpha Testing, I3D 2017; Castano 2010). Measured against ref-v2 (mip 0,
// full texture): with it, Solitude and Plains04 moved away from the reference. Off: mip 0, the point-sampled test whose average over the jittered
// rays is the coverage (the reference's rule). The texel density stays in the record (it costs nothing and a coverage-preserving mip may use it).
static const bool kRLAlphaR7FootprintMip = false;
static bool g_rlR7Limit = false;             // this ray met the 64-test limit (RayLibTrace.inl); the includer counts and clears it

bool RL_IsR7(uint instanceID)
{
	return instanceID != 0u && (AlphaInfos[instanceID - 1u].Flags & kRLAlphaR7) != 0u;
}

bool RL_AlphaBlocksR7(AlphaInfo info, uint primitive, float2 bary, float footprint)
{
	if ((info.Flags & kRLAlphaR7Character) != 0u)
		return (info.Flags & kRLAlphaR7Solid) != 0u && (info.Flags & kRLAlphaR7Skip) == 0u;
	if (primitive >= info.Triangles) {
		RL_ALPHA_UNREAD;
		return true;  // a binary test cannot be partial: solid, counted (SC10)
	}
	const uint base = info.UvBase + primitive * 2u;
	const uint2 c0 = AlphaUVs[base];
	const uint2 c1 = AlphaUVs[base + 1u];
	const float w0 = 1.0 - bary.x - bary.y;
	float2 uv = UnpackTexcoord(c0.x) * w0 + UnpackTexcoord(c0.y) * bary.x + UnpackTexcoord(c1.x) * bary.y;
	const float3 cornerAlpha = float3(uint3(c1.y, c1.y >> 8u, c1.y >> 16u) & 0xFFu) / 255.0;
	const float vertexAlpha = cornerAlpha.x * w0 + cornerAlpha.y * bary.x + cornerAlpha.z * bary.y;
	uv = uv * info.UvTransform.zw + info.UvTransform.xy;
	if (!all(isfinite(uv))) {
		RL_ALPHA_UNREAD;
		return true;
	}
	const uint densityByte = info.Flags >> 24u;
	const float uvPerUnit = densityByte != 0u ? exp2((float(densityByte) - 128.0) * 0.125) : 1.0 / kAlphaTextureWorld;
	const float footprintUV = max(footprint, 1e-3) * uvPerUnit;
	float alpha;
	[branch] if (info.Texture & kAlphaFallbackBit)
	{
		const float lod = kRLAlphaR7FootprintMip ? clamp(log2(256.0 * footprintUV), 0.0, 4.0) : 0.0;  // the 256 x 256 copy (5 mips)
		alpha = AlphaLayers.SampleLevel(AlphaSampler, float3(uv, float(info.Texture & 0xFFFFu)), lod);
	}
	else
	{
		const float lod = kRLAlphaR7FootprintMip ? clamp(log2(info.TextureSize * footprintUV), 0.0, max(info.TextureLevels - 1.0, 0.0)) : 0.0;
		alpha = AlphaTextures[NonUniformResourceIndex(info.Texture)].SampleLevel(AlphaSampler, uv, lod).a;
	}
	RL_ALPHA_DBG(alpha * info.AlphaScale * vertexAlpha, info.Threshold);
	return alpha * info.AlphaScale * vertexAlpha >= info.Threshold;
}

// True when the candidate blocks the ray. footprint: world size the ray covers there (mip choice; a coarser mip than the screen would pick
// keeps the texture reads cheap).
bool RL_AlphaBlocks(uint instanceID, uint primitive, float2 bary, float footprint)
{
	if (instanceID == 0u)
		return true;
	const AlphaInfo info = AlphaInfos[instanceID - 1u];
	[branch] if ((info.Flags & kRLAlphaR7) != 0u)
	{
		return RL_AlphaBlocksR7(info, primitive, bary, footprint);
	}
	if (primitive >= info.Triangles) {
		RL_ALPHA_UNREAD;
		return true;
	}
	const uint base = info.UvBase + primitive * 2u;
	const uint2 c0 = AlphaUVs[base];
	const uint2 c1 = AlphaUVs[base + 1u];
#if defined(RL_ALPHA_SKIP_COPIES)
	if ((info.Flags & 0x30u) != 0u && ((info.Flags & 8u) != 0u || (c1.y >> 24u) == 2u))
		return false;
#endif
	const float w0 = 1.0 - bary.x - bary.y;
	float2 uv = UnpackTexcoord(c0.x) * w0 + UnpackTexcoord(c0.y) * bary.x + UnpackTexcoord(c1.x) * bary.y;
	const float3 cornerAlpha = float3(uint3(c1.y, c1.y >> 8u, c1.y >> 16u) & 0xFFu) / 255.0;
	const float vertexAlpha = cornerAlpha.x * w0 + cornerAlpha.y * bary.x + cornerAlpha.z * bary.y;
	uv = uv * info.UvTransform.zw + info.UvTransform.xy;
	if (!all(isfinite(uv))) {
		RL_ALPHA_UNREAD;
		return true;
	}
#if defined(RL_ALPHA_FINE_MIPS)
	// Never below 64 texels across: coarser mips average the cut-out away (alpha-test fade).
	// (45j, kFlagAlphaFootprint) Never below 256 texels, the 256x256 copies always at their top
	// mip, and the threshold eased a little with the mip so thin leaves keep their coverage.
	const bool fineMips = RL_ALPHA_FINE_MIPS;
	const float minTexels = fineMips ? 256.0 : 64.0;
#endif
	const float footprintUV = max(footprint, 1e-3) / kAlphaTextureWorld;
	float alpha;
#if defined(RL_ALPHA_FINE_MIPS)
	float lod;
	[branch] if (info.Texture & kAlphaFallbackBit)
	{
		lod = fineMips ? 0.0 : clamp(log2(256.0 * footprintUV) + 0.5, 0.0, 2.0);
		alpha = AlphaLayers.SampleLevel(AlphaSampler, float3(uv, float(info.Texture & 0xFFFFu)), lod);
	}
	else
	{
		const float size = info.TextureSize;
		const float maxLod = clamp(log2(size / minTexels), 0.0, max(info.TextureLevels - 1.0, 0.0));
		lod = clamp(log2(size * footprintUV) + 0.5, 0.0, maxLod);
		alpha = AlphaTextures[NonUniformResourceIndex(info.Texture)].SampleLevel(AlphaSampler, uv, lod).a;
	}
	const float threshold = fineMips ? info.Threshold * saturate(1.0 - 0.06 * lod) : info.Threshold;
#else
	[branch] if (info.Texture & kAlphaFallbackBit)
	{
		alpha = AlphaLayers.SampleLevel(AlphaSampler, float3(uv, float(info.Texture & 0xFFFFu)), 0.0);
	}
	else
	{
		const float size = info.TextureSize;
#	if defined(RL_ALPHA_MIN_TEXELS)
		const float maxLod = clamp(log2(size / RL_ALPHA_MIN_TEXELS), 0.0, max(info.TextureLevels - 1.0, 0.0));
#	else
		const float maxLod = max(info.TextureLevels - 1.0, 0.0);
#	endif
		const float lod = clamp(log2(size * footprintUV) + 0.5, 0.0, maxLod);
		alpha = AlphaTextures[NonUniformResourceIndex(info.Texture)].SampleLevel(AlphaSampler, uv, lod).a;
	}
#endif
#if defined(RL_ALPHA_FINE_MIPS)
	RL_ALPHA_DBG(alpha * info.AlphaScale * vertexAlpha, threshold);
	return alpha * info.AlphaScale * vertexAlpha >= threshold;
#else
	RL_ALPHA_DBG(alpha * info.AlphaScale * vertexAlpha, info.Threshold);
	return alpha * info.AlphaScale * vertexAlpha >= info.Threshold;
#endif
}

#if defined(RL_ALPHA_COVERAGE)
/// (53af) Visibility.hlsli kVisHairStoch: the coverage RL_AlphaBlocks tests (same texel, mip and vertex alpha: alpha x scale x vertex alpha)
/// and the record's flags; false where RL_AlphaBlocks blocks without a test (no record / texcoord). (53al) noFloor (VisClothBlocks): the
/// footprint mip without the texel floor (the average coverage of a net's threads).
bool RL_AlphaCoverage(uint instanceID, uint primitive, float2 bary, float footprint, bool noFloor, out float o_alpha, out uint o_flags)
{
	o_alpha = 1.0;
	o_flags = 0u;
	if (instanceID == 0u)
		return false;
	const AlphaInfo info = AlphaInfos[instanceID - 1u];
	if (primitive >= info.Triangles)
		return false;
	o_flags = info.Flags;
	[branch] if ((info.Flags & (kRLAlphaR7 | kRLAlphaR7Character)) == (kRLAlphaR7 | kRLAlphaR7Character))
	{
		o_alpha = RL_AlphaBlocksR7(info, primitive, bary, footprint) ? 1.0 : 0.0;  // (R7) a fur shell: never blocks / solid
		return true;
	}
	const uint base = info.UvBase + primitive * 2u;
	const uint2 c0 = AlphaUVs[base];
	const uint2 c1 = AlphaUVs[base + 1u];
	const float w0 = 1.0 - bary.x - bary.y;
	float2 uv = UnpackTexcoord(c0.x) * w0 + UnpackTexcoord(c0.y) * bary.x + UnpackTexcoord(c1.x) * bary.y;
	const float3 cornerAlpha = float3(uint3(c1.y, c1.y >> 8u, c1.y >> 16u) & 0xFFu) / 255.0;
	const float vertexAlpha = cornerAlpha.x * w0 + cornerAlpha.y * bary.x + cornerAlpha.z * bary.y;
	uv = uv * info.UvTransform.zw + info.UvTransform.xy;
	if (!all(isfinite(uv)))
		return false;
#	if defined(RL_ALPHA_FINE_MIPS)
	const bool fineMips = RL_ALPHA_FINE_MIPS;
	const float minTexels = fineMips ? 256.0 : 64.0;
#	endif
	const float footprintUV = max(footprint, 1e-3) / kAlphaTextureWorld;
	float alpha;
	[branch] if (info.Texture & kAlphaFallbackBit)
	{
#	if defined(RL_ALPHA_FINE_MIPS)
		const float lod = fineMips ? 0.0 : clamp(log2(256.0 * footprintUV) + 0.5, 0.0, 2.0);
		alpha = AlphaLayers.SampleLevel(AlphaSampler, float3(uv, float(info.Texture & 0xFFFFu)), lod);
#	else
		alpha = AlphaLayers.SampleLevel(AlphaSampler, float3(uv, float(info.Texture & 0xFFFFu)), 0.0);
#	endif
	}
	else
	{
		const float size = info.TextureSize;
#	if defined(RL_ALPHA_FINE_MIPS)
		const float maxLod = noFloor ? max(info.TextureLevels - 1.0, 0.0) : clamp(log2(size / minTexels), 0.0, max(info.TextureLevels - 1.0, 0.0));
#	elif defined(RL_ALPHA_MIN_TEXELS)
		const float maxLod = noFloor ? max(info.TextureLevels - 1.0, 0.0) : clamp(log2(size / RL_ALPHA_MIN_TEXELS), 0.0, max(info.TextureLevels - 1.0, 0.0));
#	else
		const float maxLod = max(info.TextureLevels - 1.0, 0.0);  // (fix54m) a kernel without a texel floor (RTAO): none here either
#	endif
		const float lod = clamp(log2(size * footprintUV) + 0.5, 0.0, maxLod);
		alpha = AlphaTextures[NonUniformResourceIndex(info.Texture)].SampleLevel(AlphaSampler, uv, lod).a;
	}
	o_alpha = alpha * info.AlphaScale * vertexAlpha;
	return true;
}
#endif
