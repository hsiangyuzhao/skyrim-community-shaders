// LightShadowCache (src/Utils/LightShadowCache.cpp): one triangle over the viewport.
// Vertex shader alone, depth test off: the scissor rectangles of a kept shadow map are set back to the far plane.
// With the pixel shader, depth test "less": a kept shadow map joins the light's map of this frame (the nearer of both stays).

#ifdef VSHADER
float4 main(uint id : SV_VertexID) :
	SV_Position
{
	return float4(id == 1 ? 3.0 : -1.0, id == 2 ? -3.0 : 1.0, 1.0, 1.0);
}
#endif

#ifdef PSHADER
Texture2D<float> Kept : register(t0);

float main(float4 position : SV_Position) :
	SV_Depth
{
	return Kept[uint2(position.xy)];
}
#endif
