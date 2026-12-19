#ifndef CS_MICRO_SHADOW_HLSLI
#define CS_MICRO_SHADOW_HLSLI

// (A1 item 2) The one definition of the micro-shadow used for occlusion below the ray tracer's resolution on direct light (skin AO,
// TruePBR material AO, the composite's contact AO). The AO is read as a visibility cone (aperture) and the light is cut where it falls
// outside it: Chan 2018, "Material Advances in Call of Duty: WWII", a riff on Brinck & Maximov 2016, "The Technical Art of Uncharted 4"
// (micro-shadowing). Moved unchanged from Skin.hlsli (49h), where it was "a contact shadow approximation, totally not physically correct".
namespace MicroShadow
{
	float ApproximateDirectOcculusion(float aoVisibility, float NdotL)
	{
		float aperture = rsqrt(1.0000001 - aoVisibility);
		NdotL += 0.1;  // when using bent normals, avoids overshadowing - bent normals are just approximation anyhow
		return saturate(NdotL * aperture);
	}
}

#endif  // CS_MICRO_SHADOW_HLSLI
