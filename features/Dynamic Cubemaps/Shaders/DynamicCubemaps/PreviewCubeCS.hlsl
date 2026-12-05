// (53i) Dynamic Cubemaps > Diagnostics: face preview. Lays the six faces of a cube out as a 3 x 2 atlas (faces 0 1 2 / 3 4 5, the cube's own
// face order, each face as GetSamplingVector of UpdateCubemapCS / InferCubemapCS walks it), scaled by the preview exposure and encoded for
// display (clamped, gamma 2.2). Only used while the Diagnostics node is open.

TextureCube<float4> SourceCube : register(t0);
RWTexture2D<unorm float4> Atlas : register(u0);
SamplerState PointSampler : register(s0);

cbuffer PreviewCB : register(b0)
{
	float Scale;     // preview exposure (linear factor)
	uint FaceSize;   // atlas cell size in pixels
	uint ShowAlpha;  // 1: show the alpha channel (capture coverage) instead of the colour
	float Pad;
};

float3 SamplingVector(uint face, float2 st)
{
	const float2 uv = 2.0 * float2(st.x, 1.0 - st.y) - 1.0;
	float3 result = 0.0;
	switch (face) {
	case 0:
		result = float3(1.0, uv.y, -uv.x);
		break;
	case 1:
		result = float3(-1.0, uv.y, uv.x);
		break;
	case 2:
		result = float3(uv.x, 1.0, -uv.y);
		break;
	case 3:
		result = float3(uv.x, -1.0, uv.y);
		break;
	case 4:
		result = float3(uv.x, uv.y, 1.0);
		break;
	default:
		result = float3(-uv.x, uv.y, -1.0);
		break;
	}
	return normalize(result);
}

[numthreads(8, 8, 1)] void main(uint3 id
								: SV_DispatchThreadID) {
	if (id.x >= FaceSize * 3u || id.y >= FaceSize * 2u)
		return;
	const uint face = id.x / FaceSize + 3u * (id.y / FaceSize);
	const float2 st = (float2(id.xy % FaceSize) + 0.5) / float(FaceSize);
	const float4 c = SourceCube.SampleLevel(PointSampler, SamplingVector(face, st), 0);
	const float3 v = ShowAlpha ? c.aaa : max(c.rgb, 0.0) * Scale;
	Atlas[id.xy] = float4(pow(saturate(v), 1.0 / 2.2), 1.0);
}
