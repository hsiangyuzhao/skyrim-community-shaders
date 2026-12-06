// (45) Ray Tracing (prototype): blends the debug view colours over the lit scene (after the
// deferred composite, before transparency and post-processing).

#include "RayTracing/Common.hlsli"

Texture2D<unorm float4> DebugColor : register(t0);
RWTexture2D<float4> Scene : register(u0);
#if defined(REFLECTION_OWNER)
#	include "Common/ReflectionOwner.hlsli"
// (53p) "Reflection Owner": t0 = the SSRT specular march's owner mix (its own size; alpha 1 = written this frame), t1 = REFLECTANCE
// (DeferredCompositeCS's reflection weight: Fresnel x strength), t2 = the depth copy (sky = no owner). Size.z = Dynamic Cubemaps loaded.
Texture2D<float4> OwnerReflectance : register(t1);
Texture2D<float> OwnerDepth : register(t2);
#endif

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= Size.xy))
		return;
#if defined(REFLECTION_OWNER)
	// Every surface pixel, opaque: the owner colour x the brightness of its reflection weight; grey = no reflectance (too rough / none).
	if (OwnerDepth[dtid.xy] >= 0.99999)
		return;
	const float3 r = OwnerReflectance[dtid.xy].rgb;
	const float w = max(r.r, max(r.g, r.b));
	float3 owner = ReflectionOwner::kNone;
	[branch] if (w > 0.0)
	{
		uint ow, oh;
		DebugColor.GetDimensions(ow, oh);
		float4 o = 0.0;
		[branch] if (ow > 0u && oh > 0u)
			o = DebugColor[min(uint2(float2(dtid.xy) * float2(ow, oh) / float2(Size.xy)), uint2(ow, oh) - 1u)];
		owner = (o.a > 0.5 ? o.rgb : (Size.z != 0u ? ReflectionOwner::kCube : ReflectionOwner::kEngineSky)) * ReflectionOwner::Brightness(w);
	}
	float4 sceneColor = Scene[dtid.xy];
	sceneColor.rgb = owner;
	Scene[dtid.xy] = sceneColor;
#else
#if defined(CHAR_VS_SCREEN)
	// (53p) "Characters: RT vs Screen": t0 is the trace's visibility texture; .y the character class (TraceShadowsCS kFlagCharDebug):
	// 1 green match, 0.6 orange RT in front, 0.4 blue RT behind, 0.2 magenta nothing ray-traced, 0 nothing drawn.
	const float cls = DebugColor[dtid.xy].y;
	float4 debug = 0.0;
	if (cls > 0.9)
		debug = float4(0.1, 1.0, 0.1, 0.7);
	else if (cls > 0.5)
		debug = float4(1.0, 0.5, 0.0, 0.85);
	else if (cls > 0.3)
		debug = float4(0.1, 0.35, 1.0, 0.85);
	else if (cls > 0.1)
		debug = float4(1.0, 0.0, 1.0, 0.85);
#else
	const float4 debug = DebugColor[dtid.xy];
#endif
	if (debug.a <= 0.0)
		return;
	float4 color = Scene[dtid.xy];
	// (45g) A light tint (about 25-40 % at most, slightly desaturated) so the geometry underneath
	// stays readable in screenshots; the views' own opacities keep their relative weight.
	// Opaque entries (Raw RT Visibility) still replace the scene.
	if (debug.a >= 0.999) {
		color.rgb = debug.rgb * 0.6;
	} else {
		const float3 tint = lerp(dot(debug.rgb, float3(0.3333, 0.3333, 0.3333)).xxx, debug.rgb, 0.8) * 0.6;
		color.rgb = lerp(color.rgb, tint, saturate(debug.a * 0.6));
	}
	Scene[dtid.xy] = color;
#endif  // REFLECTION_OWNER
}
