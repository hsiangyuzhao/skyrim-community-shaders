#ifndef COMMON_OCT_NORMAL_HLSLI
#define COMMON_OCT_NORMAL_HLSLI
// (A2, contract 2026-12-19 "起点、法线、分类各一份") The octahedral normal decoders (Cigolle et al. 2014, "A Survey of Efficient Representations for
// Independent Unit Vectors"): one unfold (OctUnfold) and one decoder per storage format. A file of its own: each old-rule kernel includes it where
// its former copy stood (dxc declares intrinsics in first-use order; the old variants' DXIL must stay byte-identical, spec-r1-r2 A13).

/// 2 x 16-bit snorm (x in the low half, y in the high half): the character surface records (CharacterNormals.hlsli), the skinned and rest
/// normals (SkinCharactersCS, SkinMergedCS, SkinTessCS), the world surface records (RayOrigin.hlsli RoSmoothStart).
float3 OctDecodeSnorm16(uint p)
{
	const float2 e = float2(asint(uint2(p << 16u, p)) >> 16) * (1.0 / 32767.0);
	float3 n = float3(e, 1.0 - abs(e.x) - abs(e.y));
	const float t = max(-n.z, 0.0);
	n.xy += float2(n.x >= 0.0 ? -t : t, n.y >= 0.0 ? -t : t);
	return normalize(n);
}

/// The unfold of a float2 in [-1, 1] (unnormalised). a_wrapForm: the folded half written as 1 - |n.yx| (the form RTAO and the shading-normal
/// prep were written with), else as a shift by t = saturate(-z) (the reflections'): the same map, two roundings of it (an ulp apart).
float3 OctUnfold(float2 e, bool a_wrapForm)
{
	float3 n = float3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
	[flatten] if (a_wrapForm)
	{
		if (n.z < 0.0)
			n.xy = (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
	}
	else
	{
		const float t = saturate(-n.z);
		n.xy += float2(n.x >= 0.0 ? -t : t, n.y >= 0.0 ? -t : t);
	}
	return n;
}
/// float2 in [-1, 1]: the reflections' normals (TraceReflectCS, ReflectShadeCS: a_wrapForm false), RTAO's packed normals (RTAOTemporalCS,
/// RTAOResolveCS: true). One decoder; the rounding a parameter.
float3 OctDecodeSigned(float2 e, bool a_wrapForm)
{
	return normalize(OctUnfold(e, a_wrapForm));
}
/// 2 x 8-bit unorm (x in bits 0 - 7, y in 8 - 15): the reflection surface records' normals (TraceReflectCS, ReflectShadeCS).
float3 OctDecodeUnorm8(uint e)
{
	return OctDecodeSigned(float2(e & 0xFFu, (e >> 8) & 0xFFu) / 255.0 * 2.0 - 1.0, false);
}
/// 2 x 16-bit unorm: the reflection direction (TraceReflectCS writes it; ReflectShadeCS, ssrt_raymarch.hlsl read it).
float3 OctDecodeUnorm16(uint w)
{
	return OctDecodeSigned(float2(w & 0xFFFFu, w >> 16) / 65535.0 * 2.0 - 1.0, false);
}
/// 2 x 6-bit unorm (bits 0 - 5, 6 - 11): SSRT's smoothed RT reflection normal (ssrt_rt_smooth.hlsl).
float3 OctDecodeUnorm6(uint w)
{
	return OctDecodeSigned(float2(w & 63u, (w >> 6) & 63u) / 63.0 * 2.0 - 1.0, false);
}
/// 2 x f16 ((x - 0.5) x 4: y in the low half, x in the high half; 0 = none): the shading-normal prep's AONormal texture (TraceAOCS smooth normals,
/// Visibility.hlsli VisShadeNormalDecode). 0 where none (packed 0, or a degenerate unfold).
float3 OctDecodeHalf2(uint a_packed)
{
	if (a_packed == 0u)
		return float3(0.0, 0.0, 0.0);
	const float3 s = OctUnfold((f16tof32(uint2(a_packed >> 16, a_packed & 0xFFFFu)) - 0.5) * 4.0, true);
	const float l = length(s);
	return l > 1e-4 ? s / l : float3(0.0, 0.0, 0.0);
}

#endif  // COMMON_OCT_NORMAL_HLSLI
