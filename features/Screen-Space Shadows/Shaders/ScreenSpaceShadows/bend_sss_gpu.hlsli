// Copyright 2023 Sony Interactive Entertainment.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// If you have feedback, or found this code useful, we'd love to hear from you.
// https://www.bendstudio.com
// https://www.twitter.com/bendstudio
//
// We are *always* looking for talented graphics and technical programmers!
// https://www.bendstudio.com/careers

// Common screen space shadow projection code (GPU):
//--------------------------------------------------------------

// The main shadow generation function is WriteScreenSpaceShadow(), it will read a depth texture, and write to a shadow texture
// This code is setup to target DX12 DXC shader compiler, but has also been tested on PS5 with appropriate API remapping.
// It can compile to DX11, but requires some modifications (e.g., early-out's use of wave intrinsics is not supported in DX11).
// Note; you can customize the 'EarlyOutPixel' function to perform custom early-out logic to optimize this shader.

#define WAVE_SIZE 64           // Wavefront size of the compute shader running this code.                                                                                                                      \

//#if defined(__HLSL_VERSION) || defined(__hlsl_dx_compiler)

#define USE_HALF_PIXEL_OFFSET 1  // Apply a 0.5 texel offset when sampling a texture. Toggle this macro if the output shadow has odd, regular grid-like artefacts.

// HLSL enforces that a pixel offset in a Sample() call must be a compile time constant, which isn't always required - and in some cases can give a small perf boost if used.
#define USE_UV_PIXEL_BIAS 1  // Use Sample(uv + bias) instead of Sample(uv, bias)

//#endif

// This is the list of runtime properties to pass to the shader
// Wherever possible, it is highly recommended to have these values be compile-time constants
struct DispatchParameters
{
	// Visual configuration:
	// These values will require manual tuning.
	// All shadow computation is performed in non-linear depth space (not in world space), so tuned value choices will depend on scene depth distribution (as determined by the Projection Matrix setup).

	half SurfaceThickness;  // This is the assumed thickness of each pixel for shadow-casting, measured as a percentage of the difference in non-linear depth between the sample and FarDepthValue.
							// Recommended starting value: 0.005 (0.5%)

	half BilinearThreshold;  // Percentage threshold for determining if the difference between two depth values represents an edge, and should not perform interpolation.
							 // To tune this value, set 'DebugOutputEdgeMask' to true to visualize where edges are being detected.
							 // Recommended starting value: 0.02 (2%)

	half ShadowContrast;  // A contrast boost is applied to the transition in/out of shadow.
						  // Recommended starting value: 2 or 4. Values >= 1 are valid.

	float2 DynamicRes;

	// (45 SSS) SAMPLE_COUNT is compiled from the render (dynamic) resolution, so the per-dispatch
	// DynamicSampleCount / DynamicReadCount loop breaks are gone (the read-loop one never fired).

	// (47q) The World-Space Thickness path (45 SSS) is gone: the original Bend math only. These feed the RT_CASTER_MASK contact range.
	float4 CameraData;    // SharedData::CameraData layout (far, near, far - near, far * near)
	float3 SunDirVS;      // direction towards the sun, view space, normalized
	float2 ProjInfo;      // 1 / P00, 1 / P11 of the camera projection
	float RtContactScale;  // (45k) RT_CASTER_MASK: contact range of ray-traced occluders, in multiples of the ray tracer's bias
	float2 RtBias;         // (45k) the ray tracer's bias: constant, per unit of distance
	uint RtTileMask;       // (47r) RT_CASTER_MASK: RTCasterTiles holds the per-8x8-tile summary of RTCasterMask
	float SoftShadowAngle;  // (52e) Soft Shadows: angle of the scaled sun disc in radians (0 = off); the penumbra radius goes to PenumbraTexture
	float PenumbraNorm;     // (52e) 1 / the penumbra radius cap in pixels (PenumbraTexture holds radius x PenumbraNorm)

	bool IgnoreEdgePixels;  // If an edge is detected, the edge pixel will not contribute to the shadow.
							// If a very flat surface is being lit and rendered at an grazing angles, the edge detect may incorrectly detect multiple 'edge' pixels along that flat surface.
							// In these cases, the grazing angle of the light may subsequently produce aliasing artefacts in the shadow where these incorrect edges were detected.
							// Setting this value to true would mean that those pixels would not cast a shadow, however it can also thin out otherwise valid shadows, especially on foliage edges.
							// Recommended starting value: false, unless typical scenes have numerous large flat surfaces, in which case true.

	bool UsePrecisionOffset;  // A small offset is applied to account for an imprecise depth buffer (recommend off)

	bool BilinearSamplingOffsetMode;  // There are two modes to compute bilinear samples for shadow depth:
									  // true = sampling points for pixels are offset to the wavefront shared ray, shadow depths and starting depths are the same. Can project more jagged/aliased shadow lines in some cases.
									  // false = sampling points for pixels are not offset and start from pixel centers. Shadow depths are biased based on depth gradient across the current pixel bilinear sample. Has more issues in back-face / grazing areas.
									  // Both modes have subtle visual differences, which may / may not exaggerate depth buffer aliasing that gets projected in to the shadow.
									  // Evaluating the visual difference between each mode is recommended, then hard-coding the mode used to optimize the shader.
									  // Recommended starting value: false

	// Debug views
	bool DebugOutputEdgeMask;     // Use this to visualize edges, for tuning the 'BilinearThreshold' value.
	bool DebugOutputThreadIndex;  // Debug output to visualize layout of compute threads
	bool DebugOutputWaveIndex;    // Debug output to visualize layout of compute wavefronts, useful to sanity check the Light Coordinate is being computed correctly.

	// Culling / Early out:
	//half2 DepthBounds;					// Depth Bounds (min, max) for the on-screen volume of the light. Typically (0,1) for directional lights. Only used when 'UseEarlyOut' is true.

	//bool UseEarlyOut;					// Set to true to early-out when depth values are not within [DepthBounds] - otherwise DepthBounds is unused
	// [Optionally customize the 'EarlyOutPixel()' function to perform your own early-out logic, e.g. skipping pixels that a shadow map indicates are already fully occluded]
	// This can dramatically reduce cost when only a small portion of the pixels need a shadow term (e.g., cull out sky pixels), however it does have some overhead (~15%) in worst-case where nothing early-outs
	// Note; Early-out is most efficient when WAVE_SIZE matches the hardware wavefront size - otherwise cross wave communication is required.

	// Set sensible starting tuning values
	void SetDefaults()
	{
		SurfaceThickness = 0.005;
		BilinearThreshold = 0.02;
		ShadowContrast = 4;
		IgnoreEdgePixels = false;
		UsePrecisionOffset = false;
		BilinearSamplingOffsetMode = false;
		DebugOutputEdgeMask = false;
		DebugOutputThreadIndex = false;
		DebugOutputWaveIndex = false;
		CameraData = 0;
		SunDirVS = float3(0, 0, 1);
		ProjInfo = 1;
		RtContactScale = 0;
		RtBias = 0;
		RtTileMask = 0;
		SoftShadowAngle = 0;
		PenumbraNorm = 0.125;
	}

	// Runtime data returned from BuildDispatchList():
	half4 LightCoordinate;  // Values stored in DispatchList::LightCoordinate_Shader by BuildDispatchList()
	int2 WaveOffset;        // Values stored in DispatchData::WaveOffset_Shader by BuildDispatchList()

	// Renderer Specific Values:
	half FarDepthValue;   // Set to the Depth Buffer Value for the far clip plane, as determined by renderer projection matrix setup (typically 0).
	half NearDepthValue;  // Set to the Depth Buffer Value for the near clip plane, as determined by renderer projection matrix setup (typically 1).

	// Sampling data:
	half2 InvDepthTextureSize;  // Inverse of the texture dimensions for 'DepthTexture' (used to convert from pixel coordinates to UVs)
								// If 'PointBorderSampler' is an Unnormalized sampler, then this value can be hard-coded to 1.
								// The 'USE_HALF_PIXEL_OFFSET' macro might need to be defined if sampling at exact pixel coordinates isn't precise (e.g., if odd patterns appear in the shadow).

	// (45 SSS, upstream) TERRAIN_BLENDING ON -> TerrainBlending's blended depth (R32_FLOAT), which it
	// swaps into kPOST_ZPREPASS_COPY; must not be declared unorm. OFF -> R24_UNORM_X8 game depth.
#if defined(TERRAIN_BLENDING)
	Texture2D<float> DepthTexture;  // Depth Buffer Texture (rasterized non-linear depth, R32_FLOAT)
#else
	Texture2D<unorm half> DepthTexture;  // Depth Buffer Texture (rasterized non-linear depth)
#endif
	RWTexture2D<unorm half> OutputTexture;  // Output screen-space shadow buffer (typically single-channel, 8bit)
	RWTexture2D<unorm half> PenumbraTexture;  // (52e) Soft Shadows: penumbra radius x PenumbraNorm per shadowed pixel (written while SoftShadowAngle > 0)

	SamplerState PointBorderSampler;  // A point sampler, with Wrap Mode set to Clamp-To-Border-Color (D3D12_TEXTURE_ADDRESS_MODE_BORDER), and Border Color set to "FarDepthValue" (typically zero), or some other far-depth value out of DepthBounds.
									  // If you have issues where invalid shadows are appearing from off-screen, it is likely that this sampler is not correctly setup
};

// Forward declare:
// Generate the shadow
//	Call this function from a compute shader with thread dimensions: numthreads[WAVE_SIZE, 1, 1]
//
//	(int3)	inGroupID:			Compute shader group id register (SV_GroupID)
//	(int)	inGroupThreadId:	Compute shader group thread id register (SV_GroupThreadID)
void WriteScreenSpaceShadow(struct DispatchParameters inParameters, int3 inGroupID, int inGroupThreadID);

// Gets the start pixel coordinates for the pixels in the wavefront
// Also returns the delta to get to the next pixel after WAVE_COUNT pixels along the ray
static void ComputeWavefrontExtents(DispatchParameters inParameters, int3 inGroupID, uint inGroupThreadID, out half2 outDeltaXY, out half2 outPixelXY, out half outPixelDistance, out bool outMajorAxisX)
{
	int2 xy = inGroupID.yz * WAVE_SIZE + inParameters.WaveOffset.xy;

	//integer light position / fractional component
	half2 light_xy = floor(inParameters.LightCoordinate.xy) + 0.5;
	half2 light_xy_fraction = inParameters.LightCoordinate.xy - light_xy;
	bool reverse_direction = inParameters.LightCoordinate.w > 0.0f;

	int2 sign_xy = sign(xy);
	bool horizontal = abs(xy.x + sign_xy.y) < abs(xy.y - sign_xy.x);

	int2 axis;
	axis.x = horizontal ? (+sign_xy.y) : (0);
	axis.y = horizontal ? (0) : (-sign_xy.x);

	// Apply wave offset
	xy = axis * (int)inGroupID.x + xy;
	half2 xy_f = (half2)xy;

	// For interpolation to the light center, we only really care about the larger of the two axis
	bool x_axis_major = abs(xy_f.x) > abs(xy_f.y);
	half major_axis = x_axis_major ? xy_f.x : xy_f.y;

	half major_axis_start = abs(major_axis);
	half major_axis_end = abs(major_axis) - (half)WAVE_SIZE;

	half ma_light_frac = x_axis_major ? light_xy_fraction.x : light_xy_fraction.y;
	ma_light_frac = major_axis > 0 ? -ma_light_frac : ma_light_frac;

	// back in to screen direction
	half2 start_xy = xy_f + light_xy;

	// For the very inner most ring, we need to interpolate to a pixel centered UV, so the UV->pixel rounding doesn't skip output pixels
	half2 end_xy = lerp(inParameters.LightCoordinate.xy, start_xy, (major_axis_end + ma_light_frac) / (major_axis_start + ma_light_frac));

	// The major axis should be a round number
	half2 xy_delta = (start_xy - end_xy);

	// Inverse the read order when reverse direction is true
	half thread_step = (half)(inGroupThreadID ^ (reverse_direction ? 0 : (WAVE_SIZE - 1)));

	half2 pixel_xy = lerp(start_xy, end_xy, thread_step / (half)WAVE_SIZE);
	half pixel_distance = major_axis_start - thread_step + ma_light_frac;

	outPixelXY = pixel_xy;
	outPixelDistance = pixel_distance;
	outDeltaXY = xy_delta;
	outMajorAxisX = x_axis_major;
}

// Number of bilinear sample reads performed per-thread
#	define READ_COUNT (SAMPLE_COUNT / WAVE_SIZE + 2)

// Common shared data
groupshared half DepthData[READ_COUNT * WAVE_SIZE];

#	if defined(RT_CASTER_MASK)
// (45k) Ray Tracing "non-RT casters only": RTCasterMask (the ray tracer's visibility texture,
// declared by RaymarchCS before this include) has bit 4 of its alpha set where the visible surface
// is a ray-traced caster. Such occluder samples shadow only within a short contact range (the gap
// the ray tracer's start offset leaves); farther along the light ray only the ray tracer shadows.
groupshared uint RtCasterData[READ_COUNT * WAVE_SIZE];

// (46q) uv is over the full-size depth texture; the mask may be render-sized (Size Buffers to Render Resolution) with the same
// top-left origin, so its texel is uv x the depth texture's size (exact integers; with the mask full-size this is uv x its own
// size, as 46p), not uv x the mask's size.
// (47r) a_tileMask ("Screen Space Shadows: Tile Mask for RT Casters"): RTCasterTiles (declared by RaymarchCS too) holds per 8x8 tile of
// the mask bit 0 = some pixel is a traced caster, bit 1 = some pixel is not; a tile of only one kind answers without the mask (exact).
bool IsRtCaster(half2 uv, float2 uvToPixel, uint a_tileMask)
{
	uint w, h;
	RTCasterMask.GetDimensions(w, h);
	const int2 texel = int2(floor(float2(uv) * uvToPixel));
	if (any(texel < 0) || texel.x >= int(w) || texel.y >= int(h))
		return false;
	[branch] if (a_tileMask != 0u)
	{
		const uint kinds = RTCasterTiles.Load(int3(texel >> 3, 0));
		if (kinds == 1u)
			return true;
		if (kinds == 2u)
			return false;
	}
	return (uint(RTCasterMask.Load(int3(texel, 0)).w * 255.0 + 0.5) & 4u) != 0u;
}
#	elif defined(SSS_CONTACT_ONLY)
// (53g) Contact Only by shadow-map casters (the analogue of RtCasterData): an occluder sample the engine's sun cascades also hold
// ("map caster") shadows only within the contact length the shadow map itself loses (its depth bias plus its filter footprint); farther
// along the light the (soft) shadow map has its shadow. Occluders the map does not hold (terrain with land shadows off, needles thinner
// than a texel, anything past the cascades) keep the full Screen Space Shadows length, at every distance.
// RtTileMask bits in this variant (RaymarchCB layout unchanged): bit 0 = map-caster test on (else the 53d mask-value gate), bit 1 = the
// Sharp Contact Base Filter is in the mask (half-width 2 texels in the sun cascades, Utility.hlsl).
static const uint kSssContactMapCasters = 1u;
static const uint kSssContactSharpBase = 2u;
groupshared uint MapCasterData[READ_COUNT * WAVE_SIZE];

/// Camera-relative world position of a render-area uv and device depth, with the mask draw's own inverse (Utility.hlsl RENDER_SHADOWMASK).
float3 SssContactPosition(float2 uvRender, float depth)
{
	const float4 clip = float4(uvRender.x * 2.0 - 1.0, 1.0 - uvRender.y * 2.0, depth, 1.0);
	const float4 p = mul(SunShadowData[0].CameraViewProjInverse[0], clip);
	return p.xyz / p.w;
}

/// Inside the cascades with some map shadow left (the mask's own tests: device depth against the last split; the fade not yet at 0).
bool SssContactInCascades(float depth, float3 P)
{
	if (depth >= 0.999999 || depth <= 0.0 || !(SunShadowData[0].EndSplitDistances.z >= depth))
		return false;
	return 1.0 - pow(saturate(dot(P, P) / SunShadowData[0].ShadowLightParam.z), 8) > 0.0;
}

/// Cascade c holds the occluder at P: at least 2 of the 4 texels around its lookup are at or in front of it along the light (within the
/// mask's depth threshold plus 1.5 texels of depth, for surfaces slanted to the light).
bool SssContactInCascade(uint c, float threshold, float3 P, SamplerState samp)
{
	const float4x3 m = SunShadowData[0].ShadowMapProj[0][c];
	const float3 ls = mul(transpose(m), float4(P, 1.0));
	if (any(ls.xy < 0.0) || any(ls.xy > 1.0))
		return false;
	uint w, h, e;
	SunShadowCascades.GetDimensions(w, h, e);
	const float uvPerUnit = length(float3(m[0][0], m[1][0], m[2][0]));
	const float depthPerUnit = length(float3(m[0][2], m[1][2], m[2][2]));
	const float texelDepth = depthPerUnit / max(uvPerUnit * float(w), 1e-20);  // one texel, in depth units
	const float4 z = SunShadowCascades.GatherRed(samp, float3(ls.xy, float(c)));
	const float4 front = z <= ls.z + (threshold + 1.5 * texelDepth) ? 1.0 : 0.0;
	return dot(front, 1.0) >= 2.0;
}

/// The occluder sample (render-area uv, device depth) is a shadow-map caster: its cascade by the mask's rules (Utility.hlsl); in the
/// cascade 0 / 1 blend either cascade; past the last split or where the fade has removed the map's shadow, never.
bool SssContactIsMapCaster(float2 uvRender, float depth, SamplerState samp)
{
	const float3 P = SssContactPosition(uvRender, depth);
	if (!SssContactInCascades(depth, P))
		return false;
	uint c = 0;
	float threshold = SunShadowData[0].AlphaTestRef.y;
	if (2.5 < SunShadowData[0].EndSplitDistances.w && SunShadowData[0].EndSplitDistances.y < depth) {
		c = 2;
		threshold = SunShadowData[0].AlphaTestRef.z;
	} else if (SunShadowData[0].EndSplitDistances.x < depth) {
		c = 1;
		threshold = SunShadowData[0].AlphaTestRef.z;
	}
	bool inMap = SssContactInCascade(c, threshold, P, samp);
	[branch] if (!inMap && c == 0 && SunShadowData[0].StartSplitDistances.y < depth)
		inMap = SssContactInCascade(1, SunShadowData[0].AlphaTestRef.z, P, samp);
	return inMap;
}

/// Contact length of cascade c in game units, before the scale: its depth bias in units plus its filter's half-width in units.
float SssContactCascadeLength(uint c, float threshold, bool sharpBase)
{
	const float4x3 m = SunShadowData[0].ShadowMapProj[0][c];
	uint w, h, e;
	SunShadowCascades.GetDimensions(w, h, e);
	const float ux = length(float3(m[0][0], m[1][0], m[2][0])), uy = length(float3(m[0][1], m[1][1], m[2][1]));
	const float depthPerUnit = length(float3(m[0][2], m[1][2], m[2][2]));
	const float texelUnits = 0.5 * (1.0 / max(ux * float(w), 1e-20) + 1.0 / max(uy * float(h), 1e-20));
	const float biasUnits = threshold / max(depthPerUnit, 1e-20);
	// The mask's tent half-width in texels (Utility.hlsl GetSmoothShadowVisibility): 2 with the Sharp Contact Base Filter, else from the
	// Poisson radius R = fPoissonRadiusScale / (1 + c) texels: sqrt(1.703 R^2 + 1), 1 to 4.
	const float radius = SunShadowData[0].ShadowSampleParam.z / (1.0 + float(c)) * float(w);
	const float halfWidth = sharpBase ? 2.0 : clamp(sqrt(1.703 * radius * radius + 1.0), 1.0, 4.0);
	return biasUnits + halfWidth * texelUnits;
}

/// The receiver's contact length L (game units): (scale / 2) x its cascade's length, blended across the cascade 0 / 1 seam like the mask,
/// at least scale x the constant bias, / the fade; no limit (1e30) where the mask has no map shadow.
float SssContactLength(float depth, float3 P, float scale, float floorLength, bool sharpBase)
{
	if (depth >= 0.999999 || depth <= 0.0 || !(SunShadowData[0].EndSplitDistances.z >= depth))
		return 1e30;
	const float fade = 1.0 - pow(saturate(dot(P, P) / SunShadowData[0].ShadowLightParam.z), 8);
	if (!(fade > 0.0))
		return 1e30;
	uint c = 0;
	float threshold = SunShadowData[0].AlphaTestRef.y;
	if (2.5 < SunShadowData[0].EndSplitDistances.w && SunShadowData[0].EndSplitDistances.y < depth) {
		c = 2;
		threshold = SunShadowData[0].AlphaTestRef.z;
	} else if (SunShadowData[0].EndSplitDistances.x < depth) {
		c = 1;
		threshold = SunShadowData[0].AlphaTestRef.z;
	}
	float L = SssContactCascadeLength(c, threshold, sharpBase);
	[branch] if (c == 0 && SunShadowData[0].StartSplitDistances.y < depth)
	{
		const float blend = smoothstep(0.0, 1.0, (depth - SunShadowData[0].StartSplitDistances.y) / (SunShadowData[0].EndSplitDistances.x - SunShadowData[0].StartSplitDistances.y));
		L = lerp(L, SssContactCascadeLength(1, SunShadowData[0].AlphaTestRef.z, sharpBase), blend);
	}
	L = max(0.5 * scale * L, floorLength);
	return min(L / fade, 1e30);
}
#	endif

// Generate the shadow
//	Call this function from a compute shader with thread dimensions: numthreads[WAVE_SIZE, 1, 1]
//
//	(int3)	inGroupID:			Compute shader group id register (SV_GroupID)
//	(int)	inGroupThreadId:	Compute shader group thread id register (SV_GroupThreadID)
void WriteScreenSpaceShadow(DispatchParameters inParameters, int3 inGroupID, int inGroupThreadID)
{
	half2 xy_delta;
	half2 pixel_xy;
	half pixel_distance;
	bool x_axis_major;  // major axis is x axis? abs(xy_delta.x) > abs(xy_delta.y).

	ComputeWavefrontExtents(inParameters, (int3)inGroupID, inGroupThreadID.x, xy_delta, pixel_xy, pixel_distance, x_axis_major);

	// Read in the depth values
	half sampling_depth[READ_COUNT];
	half shadowing_depth[READ_COUNT];
	half depth_thickness_scale[READ_COUNT];
	half sample_distance[READ_COUNT];
#	if defined(RT_CASTER_MASK)
	bool rt_caster[READ_COUNT];
#	elif defined(SSS_CONTACT_ONLY)
	// (53g) Off (RtTileMask bit 0 clear): every sample counts as a map caster, i.e. the 53d cut of all occluders beyond the gated range.
	const bool map_casters = (inParameters.RtTileMask & kSssContactMapCasters) != 0u;
	bool map_caster[READ_COUNT];
#	endif

	const half direction = -inParameters.LightCoordinate.w;
	const half z_sign = inParameters.NearDepthValue > inParameters.FarDepthValue ? -1 : +1;

	int i;
	bool is_edge = false;
	bool skip_pixel = false;

#	if defined(RIGHT)
	pixel_xy.x += 1.0 / inParameters.InvDepthTextureSize.x;
#	endif

	half2 write_xy = floor(pixel_xy);

	[unroll] for (i = 0; i < READ_COUNT; i++)
	{
		// We sample depth twice per pixel per sample, and interpolate with an edge detect filter
		// Interpolation should only occur on the minor axis of the ray - major axis coordinates should be at pixel centers
		half2 read_xy = floor(pixel_xy);

		// (47q) The original order (the World-Space Thickness path's coordinate variant is gone).
		half2 coord_scale = inParameters.InvDepthTextureSize;
		read_xy *= inParameters.DynamicRes;

#	if defined(VR)
		read_xy *= half2(0.5, 1.0);
#	endif

		half minor_axis = x_axis_major ? pixel_xy.y : pixel_xy.x;

		// If a pixel has been detected as an edge, then optionally (inParameters.IgnoreEdgePixels) don't include it in the shadow
		const half edge_skip = 1e20;  // if edge skipping is enabled, apply an extreme value/blend on edge samples to push the value out of range

		half2 depths;
		half bilinear = frac(minor_axis) - 0.5;

#	if USE_HALF_PIXEL_OFFSET
		read_xy += 0.5;
#	endif

		half bias = bilinear > 0 ? 1 : -1;
		half2 offset_xy = half2(x_axis_major ? 0 : bias, x_axis_major ? bias : 0);

		// HLSL enforces that a pixel offset is a compile-time constant, which isn't strictly required (and can sometimes be a bit faster)
		// So this fallback will use a manual uv offset instead
		half2 coord = read_xy * coord_scale;
		half2 coord_with_offset = (read_xy + offset_xy) * coord_scale;

#	if defined(VR)
#		if defined(RIGHT)
		// Right eye: valid UV range is [0.5, 1.0]
		bool coord_out_of_eye = coord.x < 0.5 * inParameters.DynamicRes.x;
		bool coord_offset_out_of_eye = coord_with_offset.x < 0.5 * inParameters.DynamicRes.x;
#		else
		// Left eye: valid UV range is [0.0, 0.5)
		bool coord_out_of_eye = coord.x >= 0.5 * inParameters.DynamicRes.x;
		bool coord_offset_out_of_eye = coord_with_offset.x >= 0.5 * inParameters.DynamicRes.x;
#		endif

		depths.x = coord_out_of_eye ? 1.0 : inParameters.DepthTexture.SampleLevel(inParameters.PointBorderSampler, coord, 0);
		depths.y = coord_offset_out_of_eye ? 1.0 : inParameters.DepthTexture.SampleLevel(inParameters.PointBorderSampler, coord_with_offset, 0);

		depths.x = lerp(depths.x, 1.0, (float)(depths.x == 0));  // Stencil area
		depths.y = lerp(depths.y, 1.0, (float)(depths.y == 0));  // Stencil area
#	else
		// (48n, official CS #3089) Under dynamic resolution (DLSS) the render area is the texture's top-left, and the border
		// sampler only covers reads past the texture: reads past the render area are off-screen too, not last frame's depth.
		depths.x = all(coord < inParameters.DynamicRes) ? inParameters.DepthTexture.SampleLevel(inParameters.PointBorderSampler, coord, 0) : inParameters.FarDepthValue;
		depths.y = all(coord_with_offset < inParameters.DynamicRes) ? inParameters.DepthTexture.SampleLevel(inParameters.PointBorderSampler, coord_with_offset, 0) : inParameters.FarDepthValue;
#	endif

		// Depth thresholds (bilinear/shadow thickness) are based on a fractional ratio of the difference between sampled depth and the far clip depth
		depth_thickness_scale[i] = abs(inParameters.FarDepthValue - depths.x);

		// If depth variance is more than a specific threshold, then just use point filtering
		bool use_point_filter = abs(depths.x - depths.y) > depth_thickness_scale[i] * inParameters.BilinearThreshold;

		// Store for debug output when inParameters.DebugOutputEdgeMask is true
		if (i == 0)
			is_edge = use_point_filter;

		// The pixel starts sampling at this depth
		sampling_depth[i] = depths.x;

		half edge_depth = inParameters.IgnoreEdgePixels ? edge_skip : depths.x;
		// Any sample in this wavefront is possibly interpolated towards the bilinear sample
		// So use should use a shadowing depth that is further away, based on the difference between the two samples
		half shadow_depth = depths.x + abs(depths.x - depths.y) * z_sign;

		// Shadows cast from this depth
		shadowing_depth[i] = use_point_filter ? edge_depth : shadow_depth;
#	if defined(RT_CASTER_MASK)
		// Both taps of the sample: a traced caster's silhouette pixel the mask missed still counts.
		uint depthWidth, depthHeight;
		inParameters.DepthTexture.GetDimensions(depthWidth, depthHeight);
		const float2 uvToPixel = float2(depthWidth, depthHeight);
		rt_caster[i] = IsRtCaster(coord, uvToPixel, inParameters.RtTileMask) || IsRtCaster(coord_with_offset, uvToPixel, inParameters.RtTileMask);
#	elif defined(SSS_CONTACT_ONLY)
		// (53g) The sample's main tap (its shadowing depth is this tap's, or farther with the bilinear offset); coord is over the full
		// depth texture, the render area its top-left DynamicRes.
		map_caster[i] = true;
		[branch] if (map_casters)
			map_caster[i] = SssContactIsMapCaster(float2(coord) / float2(inParameters.DynamicRes), depths.x, inParameters.PointBorderSampler);
#	endif

		// Store for later
		sample_distance[i] = pixel_distance + (WAVE_SIZE * i) * direction;

		// Iterate to the next pixel along the ray. This will be WAVE_SIZE pixels along the ray...
		pixel_xy += xy_delta * direction;
	}

	// Write the shadow depths to LDS
	[unroll] for (i = 0; i < READ_COUNT; i++)
	{
		// Perspective correct the shadowing depth, in this space, all light rays are parallel
		half stored_depth = (shadowing_depth[i] - inParameters.LightCoordinate.z) / sample_distance[i];

		if (i != 0) {
			// For pixels within sampling distance of the light, it is possible that sampling will
			// overshoot the light coordinate for extended reads. We want to ignore these samples
			stored_depth = sample_distance[i] > 0 ? stored_depth : 1e10;
		}

		// Store the depth values in groupshared
		int idx = (i * WAVE_SIZE) + inGroupThreadID.x;
		DepthData[idx] = stored_depth;
#	if defined(RT_CASTER_MASK)
		RtCasterData[idx] = rt_caster[i] ? 1u : 0u;
#	elif defined(SSS_CONTACT_ONLY)
		MapCasterData[idx] = map_caster[i] ? 1u : 0u;
#	endif
	}

	// Sync wavefronts now groupshared DepthData is written
	GroupMemoryBarrierWithGroupSync();

#	if defined(VR)
	// Check if the pixel we're writing to is on the correct eye side
	half writeX = write_xy.x * inParameters.InvDepthTextureSize.x;

#		if defined(RIGHT)
	if (writeX < 0.0)
		return;
#		else
	if (writeX > 1.0)
		return;
#		endif
#	endif

	half start_depth = sampling_depth[0];

	if (start_depth == 0.0 || start_depth == 1.0)
		return;

	// lerp away from far depth by a tiny fraction?
	if (inParameters.UsePrecisionOffset)
		start_depth = lerp(start_depth, inParameters.FarDepthValue, -1.0 / 0xFFFF);

	// perspective correct the depth
	start_depth = (start_depth - inParameters.LightCoordinate.z) / sample_distance[0];

	// Start by reading the next value
	int sample_index = inGroupThreadID.x + 1;

#	if defined(RT_CASTER_MASK) || defined(SSS_CONTACT_ONLY)
	// (53b) SSS_CONTACT_ONLY (Volumetric Shadows' Soft Sun Shadows on, Ray Tracing not merging the sun): the same range for every occluder.
	// (45k) RT_CASTER_MASK: the contact range of ray-traced occluders (game units) and the game units travelled along the light ray per
	// sample. (47q) Only this variant computes them now (the World-Space Thickness path that shared the block is gone; unchanged math).
	float world_per_sample = 0;
	float rt_contact = 0;
	{
		const float4 cam = inParameters.CameraData;
		const float view_z = max(cam.w / (-sampling_depth[0] * cam.z + cam.x), 1.0);
		rt_contact = inParameters.RtContactScale * (inParameters.RtBias.x + inParameters.RtBias.y * view_z);
#		if defined(SSS_CONTACT_ONLY) && !defined(RT_CASTER_MASK)
		// (53g) Map casters shadow within the receiver's contact length L: what the shadow map loses at this receiver (its cascade's depth
		// bias and filter half-width, blended across the cascade seam, / the fade), at least RtContactScale x the constant bias. No mask gate.
		[branch] if (map_casters)
		{
			const float2 uv_render = (float2(write_xy) + 0.5) * float2(inParameters.InvDepthTextureSize);
			const float3 P = SssContactPosition(uv_render, sampling_depth[0]);
			const bool sharp_base = (inParameters.RtTileMask & kSssContactSharpBase) != 0u;
			rt_contact = SssContactLength(sampling_depth[0], P, inParameters.RtContactScale, inParameters.RtContactScale * inParameters.RtBias.x,
				sharp_base);
		}
		else
		{
			// (53d, fallback) Contact Only cuts only inside the shadow map's shadow: where the (softened) sun mask says lit, the shadow map does
			// not have what Screen Space Shadows finds there, so it keeps its full length; in soft shadow (mask <= 0.90) only contacts; between,
			// the range grows smoothly. SunShadowMask: RaymarchCS t3, same top-left origin.
			const float m = SunShadowMask.Load(int3(int2(write_xy), 0)).x;
			const float lit = smoothstep(0.90, 0.99, m);
			rt_contact /= max(1.0 - lit, 1e-20);  // lit = 1: no cut anywhere (also where the march's units per sample explode)
		}
#		endif

		// Game units travelled along the light ray per sample: screen motion of P + t*L is
		// |L.xy - s * L.z| / z in tan units per unit t, with s this pixel's view ray (x/z, y/z).
		const float2 ndc = float2(2.0 * (write_xy.x + 0.5) * inParameters.InvDepthTextureSize.x - 1.0, 1.0 - 2.0 * (write_xy.y + 0.5) * inParameters.InvDepthTextureSize.y);
		const float2 s = ndc * inParameters.ProjInfo.xy;
		const float screen_rate = length(inParameters.SunDirVS.xy - s * inParameters.SunDirVS.z);
		const float tan_per_pixel = 2.0 * abs(inParameters.ProjInfo.y) * inParameters.InvDepthTextureSize.y;
		const float pixels_per_sample = length((float2)xy_delta) / WAVE_SIZE;
		world_per_sample = pixels_per_sample * view_z * tan_per_pixel / max(screen_rate, 1e-4);
	}
#	endif

	// This is the inverse of how large the shadowing window is for the projected sample data.
	// All values in the LDS sample list are scaled by 1.0 / sample_distance, such that all light directions become parallel.
	// The multiply by sample_distance[0] here is to compensate for the projection divide in the data.
	// The 1.0 / inParameters.SurfaceThickness is to adjust user selected thickness. So a 0.5% thickness will scale depth values from [0,1] to [0,200]. The shadow window is always 1 wide.
	// 1.0 / depth_thickness_scale[0] is because SurfaceThickness is percentage of remaining depth between the sample and the far clip - not a percentage of the full depth range.
	// The min() function is to make sure the window is a minimum width when very close to the light. The +direction term will bias the result so the pixel at the very center of the light is either fully lit or shadowed
	half depth_scale = min(sample_distance[0] + direction, 1.0 / inParameters.SurfaceThickness) * sample_distance[0] / depth_thickness_scale[0];

	start_depth = start_depth * depth_scale - z_sign;

	half result = 0;
	// (52e) Soft Shadows: the first sample (nearest occluder along the light) that casts at least half a shadow after the contrast.
	const bool soft = inParameters.SoftShadowAngle > 0.0;
	half first_hit = SAMPLE_COUNT;

	{
		half4 shadow_value = 1;

#	if defined(RT_CASTER_MASK)
#		define SSS_RT_CASTER_FILTER(i)                                                       \
			/* (45k) A ray-traced occluder beyond its contact range casts nothing here. */ \
			if (RtCasterData[sample_index + i] && (i + 1) * world_per_sample > rt_contact) \
				depth_delta = 1;
#	elif defined(SSS_CONTACT_ONLY)
#		define SSS_RT_CASTER_FILTER(i)                                                                                  \
			/* (53g) Contact only: a shadow-map caster beyond the contact length casts nothing (the soft shadow map has it). */ \
			if (MapCasterData[sample_index + i] && (i + 1) * world_per_sample > rt_contact)                                   \
				depth_delta = 1;
#	else
#		define SSS_RT_CASTER_FILTER(i)
#	endif

		[branch] if (soft)
		{
			// Shadow value after the contrast below 0.5 <=> depth_delta < (contrast - 0.5) / contrast.
			const half hit_threshold = (inParameters.ShadowContrast - 0.5) / max(inParameters.ShadowContrast, 0.5);
			[unroll] for (i = 0; i < SAMPLE_COUNT; i++)
			{
				half depth_delta = abs(start_depth - DepthData[sample_index + i] * depth_scale);
				SSS_RT_CASTER_FILTER(i)
				shadow_value[i & 3] = min(shadow_value[i & 3], depth_delta);
				first_hit = min(first_hit, depth_delta < hit_threshold ? (half)i : (half)SAMPLE_COUNT);
			}
		}
		else
		{
			[unroll] for (i = 0; i < SAMPLE_COUNT; i++)
			{
				half depth_delta = abs(start_depth - DepthData[sample_index + i] * depth_scale);
				SSS_RT_CASTER_FILTER(i)

				// By using 4 values, the average shadow can be taken, which can help soften single-pixel shadows.
				shadow_value[i & 3] = min(shadow_value[i & 3], depth_delta);
			}
		}
#	undef SSS_RT_CASTER_FILTER

		// Apply the contrast value.
		// A value of 0 indicates a sample was exactly matched to the reference depth (and the result is fully shadowed)
		// We want some boost to this range, so samples don't have to exactly match to produce a full shadow.
		shadow_value = saturate(shadow_value * (inParameters.ShadowContrast) + (1 - inParameters.ShadowContrast));

		// Take the average of 4 samples, this is useful to reduces aliasing noise in the source depth, especially with long shadows.
		result = dot(shadow_value, 0.25);
	}

	// Asking the GPU to write scattered single-byte pixels isn't great,
	// But thankfully the latency is hidden by all the work we're doing...
	inParameters.OutputTexture[(int2)write_xy] = result;

	// (52e) Soft Shadows: penumbra width at the receiver = occluder distance along the light x the (scaled) sun disc angle. The occluder is
	// (first_hit + 1) samples away; on screen that distance x angle is (first_hit + 1) x pixels per sample x angle / screen rate (the view
	// distance cancels; screen rate = |L.xy - s * L.z|, as the RT_CASTER_MASK range above). Stored as the radius (half the width), capped.
	[branch] if (soft)
	{
		float penumbra = 0.0;
		if (first_hit < SAMPLE_COUNT && result < 0.999) {
			const float2 ndc = float2(2.0 * (write_xy.x + 0.5) * inParameters.InvDepthTextureSize.x - 1.0, 1.0 - 2.0 * (write_xy.y + 0.5) * inParameters.InvDepthTextureSize.y);
			const float2 s = ndc * inParameters.ProjInfo.xy;
			const float screen_rate = length(inParameters.SunDirVS.xy - s * inParameters.SunDirVS.z);
			const float pixels_per_sample = length((float2)xy_delta) / WAVE_SIZE;
			const float width = ((float)first_hit + 1.0) * pixels_per_sample * inParameters.SoftShadowAngle / max(screen_rate, 1e-3);
			penumbra = saturate(0.5 * width * inParameters.PenumbraNorm);
		}
		inParameters.PenumbraTexture[(int2)write_xy] = penumbra;
	}
}
