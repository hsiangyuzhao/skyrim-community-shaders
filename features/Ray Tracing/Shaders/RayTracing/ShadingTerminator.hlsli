#ifndef RT_SHADING_TERMINATOR_HLSLI
#define RT_SHADING_TERMINATOR_HLSLI

// (U3-3, refout contract "character RT shadow" U3) THE terminator correction of the direct light, in Lighting's shading stage only (Lighting.hlsl
// includes this with RT_POINT_SHADOWS and LIGHT_LIMIT_FIX). Chiang, Li & Burley 2019 ("Taming the Shadow Terminator", SIGGRAPH Talks; Cycles
// bump_shadowing_term): g = (Nr . L) / ((Nsh . L) (Nr . Nsh)), G = g + g^2 - g^3 for g < 1, 1 from g >= 1 on, where
//   Nr   the REFERENCE normal: the normal of the surface the shadow rays start from, written per pixel by the trace pass from the receiving surface's
//        record (Visibility.hlsli ReceiverSurfaceAt / ReferenceNormalStore: the smooth surface's Ns with the lifted start, the triangle's Ng with the
//        flat one), the same normal the traces' horizon decides with -- so G reaches 0 where that horizon turns the light off (Nr . L = 0);
//   Nsh  this frame's real shading normal, the one the fragment's BRDF uses (with its normal map).
// It multiplies the direct REFLECTION of the sun and of every point light: the BRDF's diffuse, coat and specular (Nsh = the normal that BRDF
// uses), the wet layers' direct specular (the wet film and the wetness specular, each with its own layer normal) and the LOD land blend's
// direct diffuse; the transmission terms (skin subsurface transmission, back / soft / rim light, PBR transmission) are independent and never take it. The ray-traced visibility stays the geometry's and the
// materials' transmission alone: V' = V x G, so a geometric visibility of 0 still gives no direct reflection, whatever the normal map says.
// No reference normal at the pixel (a world surface, a card, a frame without one, the texture unbound: w = 0) or a fragment that is not the traced
// depth surface (forward fragments, reflections): G = 1. The halves where the term has no meaning: Nsh . L <= 0 (the BRDF's own dark side) 1;
// Nr . L <= 0 (the reference surface faces away) 0; Nr . Nsh <= 0 (the denominator has no valid sign: normals more than 90 degrees apart) 1.
// The switch is "Soft Terminator on Characters (Chiang 2019)" (Diagnostics > Debug Options): off, the texture is not bound (G = 1).
namespace RTTerminator
{
	Texture2D<unorm float4> ReferenceNormal : register(t67);  // RayTracing::kRefNormalSlot (Backend refNormal_): xyz = n / 2 + 1/2, w 1 (0 = none)

	/// This fragment's reference normal (0: none). a_traced: the fragment is the traced depth surface (deferred, in the world, not a reflection).
	float3 ReferenceNormalAt(float2 a_position, bool a_traced)
	{
		[branch] if (!a_traced)
			return 0.0;
		const float4 e = ReferenceNormal.Load(int3(int2(a_position), 0));
		[branch] if (e.w < 0.5)
			return 0.0;
		const float3 n = e.xyz * 2.0 - 1.0;
		const float l = length(n);
		return l > 1e-3 ? n / l : float3(0.0, 0.0, 0.0);
	}

	/// THE term G for the reference normal a_nr (0: none, G 1), the shading normal a_nsh and the unit light direction a_l.
	float Term(float3 a_nr, float3 a_nsh, float3 a_l)
	{
		[branch] if (all(a_nr == 0.0))
			return 1.0;
		const float cosS = dot(a_nsh, a_l);
		if (!(cosS > 0.0))
			return 1.0;
		const float cosR = dot(a_nr, a_l);
		if (cosR <= 0.0)
			return 0.0;
		const float cosRS = dot(a_nr, a_nsh);
		if (!(cosRS > 0.0))
			return 1.0;
		const float g = cosR / (cosS * cosRS);
		return g >= 1.0 ? 1.0 : g * (1.0 + g - g * g);
	}
}

#endif  // RT_SHADING_TERMINATOR_HLSLI
