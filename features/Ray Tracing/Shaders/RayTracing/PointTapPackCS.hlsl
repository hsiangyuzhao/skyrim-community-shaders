// (53aa) Penumbra v2: Fast Path (Point Light Shadows > Advanced), F1: the per-pixel record PointDenoiseV2FastCS's spatial taps read instead of
// PLIdx + PLVis (two RGBA8 loads -> one R32G32_UINT load per tap). x = the four slot ids (PointDenoiseV2CS's Ids(): byte & 0x7F, slot s in
// byte s), y = the four ray bytes (slot s in byte s). Both are the exact bytes of the UNORM textures (b / 255 x 255 + 0.5 truncates to b);
// PointDenoiseV2FastCS turns a ray byte back into the very float the UNORM view returns through a table read via an R8_UNORM view.
// Render area only (Size.xy), the denoiser's dispatch.

#include "RayTracing/Common.hlsli"

Texture2D<unorm float4> PLVis : register(t0);
Texture2D<unorm float4> PLIdx : register(t1);

RWTexture2D<uint2> OutPacked : register(u0);

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= Size.xy))
		return;
	const uint4 ids = uint4(PLIdx[dtid.xy] * 255.0 + 0.5) & 0x7Fu;
	const uint4 vis = uint4(PLVis[dtid.xy] * 255.0 + 0.5);
	OutPacked[dtid.xy] = uint2(ids.x | (ids.y << 8u) | (ids.z << 16u) | (ids.w << 24u), vis.x | (vis.y << 8u) | (vis.z << 16u) | (vis.w << 24u));
}
