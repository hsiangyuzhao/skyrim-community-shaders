#if defined(UNDERWATERMASK)

struct VS_INPUT
{
	float4 Position : POSITION0;
};

struct VS_OUTPUT
{
	float4 Position : SV_POSITION0;
};

#	ifdef VSHADER

VS_OUTPUT main(VS_INPUT input)
{
	VS_OUTPUT vsout;

	float z = min(1, 1e-4 * max(0, input.Position.z - 70000)) * 0.5 + input.Position.z;
	vsout.Position = float4(input.Position.xy, z, 1);

	return vsout;
}
#	endif

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float4 Color : SV_Target0;
};

#	ifdef PSHADER
PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;

	psout.Color = 1;

	return psout;
}
#	endif

#else

#	include "Common/FrameBuffer.hlsli"
#	include "Common/MotionBlur.hlsli"
#	include "Common/Permutation.hlsli"
#	include "Common/Random.hlsli"
#	include "Common/Color.hlsli"

#	define WATER

#	include "Common/SharedData.hlsli"

struct VS_INPUT
{
#	if defined(SPECULAR) || defined(UNDERWATER) || defined(STENCIL) || defined(SIMPLE)
	float4 Position : POSITION0;
#		if defined(NORMAL_TEXCOORD)
	float2 TexCoord0 : TEXCOORD0;
#		endif
#		if defined(VC)
	float4 Color : COLOR0;
#		endif
#	endif

#	if defined(LOD)
	float4 Position : POSITION0;
#		if defined(VC)
	float4 Color : COLOR0;
#		endif
#	endif
#	if defined(VR)
	uint InstanceID : SV_INSTANCEID;
#	endif  // VR
};

struct VS_OUTPUT
{
#	if defined(SPECULAR) || defined(UNDERWATER)
	float4 HPosition : SV_POSITION0;
	float4 FogParam : COLOR0;
	float4 WPosition : TEXCOORD0;
	float4 TexCoord1 : TEXCOORD1;
	float4 TexCoord2 : TEXCOORD2;
#		if defined(WADING) || (defined(FLOWMAP) && (defined(REFRACTIONS) || defined(BLEND_NORMALS))) || (defined(VERTEX_ALPHA_DEPTH) && defined(VC)) || ((defined(SPECULAR) && NUM_SPECULAR_LIGHTS == 0) && defined(FLOWMAP) /*!defined(NORMAL_TEXCOORD) && !defined(BLEND_NORMALS) && !defined(VC)*/)
	float4 TexCoord3 : TEXCOORD3;
#		endif
#		if defined(FLOWMAP)
	nointerpolation float TexCoord4 : TEXCOORD4;
#		endif
#		if NUM_SPECULAR_LIGHTS == 0
	float4 MPosition : TEXCOORD5;
#		endif
#	endif

#	if defined(SIMPLE)
	float4 HPosition : SV_POSITION0;
	float4 FogParam : COLOR0;
	float4 WPosition : TEXCOORD0;
	float4 TexCoord1 : TEXCOORD1;
	float4 TexCoord2 : TEXCOORD2;
	float4 MPosition : TEXCOORD5;
#	endif

#	if defined(LOD)
	float4 HPosition : SV_POSITION0;
	float4 FogParam : COLOR0;
	float4 WPosition : TEXCOORD0;
	float4 TexCoord1 : TEXCOORD1;
#	endif

#	if defined(STENCIL)
	float4 HPosition : SV_POSITION0;
	float4 WorldPosition : POSITION1;
	float4 PreviousWorldPosition : POSITION2;
#	endif

	float4 NormalsScale : TEXCOORD8;
#	if defined(VR)
	float ClipDistance : SV_ClipDistance0;  // o11
	float CullDistance : SV_CullDistance0;  // p11
#	endif  // VR
};

#	ifdef VSHADER

cbuffer PerTechnique : register(b0)
{
#		if !defined(VR)
	float4 QPosAdjust[1] : packoffset(c0);
#		else
	float4 QPosAdjust[2] : packoffset(c0);
#		endif  // VR
};

cbuffer PerMaterial : register(b1)
{
	float4 VSFogParam : packoffset(c0);
	float4 VSFogNearColor : packoffset(c1);
	float4 VSFogFarColor : packoffset(c2);
	float4 NormalsScroll0 : packoffset(c3);
	float4 NormalsScroll1 : packoffset(c4);
	float4 NormalsScale : packoffset(c5);
};

cbuffer PerGeometry : register(b2)
{
#		if !defined(VR)
	row_major float4x4 World[1] : packoffset(c0);
	row_major float4x4 PreviousWorld[1] : packoffset(c4);
	row_major float4x4 WorldViewProj[1] : packoffset(c8);
	float3 ObjectUV : packoffset(c12);
	float4 CellTexCoordOffset : packoffset(c13);
#		else   // VR has 25 vs 13 entries
	row_major float4x4 World[2] : packoffset(c0);
	row_major float4x4 PreviousWorld[2] : packoffset(c8);
	row_major float4x4 WorldViewProj[2] : packoffset(c16);
	float3 ObjectUV : packoffset(c24);
	float4 CellTexCoordOffset : packoffset(c25);
#		endif  // VR
};

VS_OUTPUT main(VS_INPUT input)
{
	VS_OUTPUT vsout;

	uint eyeIndex = Stereo::GetEyeIndexVS(
#		if defined(VR)
		input.InstanceID
#		endif
	);
	vsout.NormalsScale = NormalsScale;

	float4 inputPosition = float4(input.Position.xyz, 1.0);
	float4 worldPos = mul(World[eyeIndex], inputPosition);
	float4 worldViewPos = mul(WorldViewProj[eyeIndex], inputPosition);

	float heightMult = min((1.0 / 10000.0) * max(worldViewPos.z - 70000, 0), 1);

	vsout.HPosition.xy = worldViewPos.xy;
	vsout.HPosition.z = heightMult * 0.5 + worldViewPos.z;
	vsout.HPosition.w = worldViewPos.w;

#		if defined(STENCIL)
	vsout.WorldPosition = worldPos;
	vsout.PreviousWorldPosition = mul(PreviousWorld[eyeIndex], inputPosition);
#		else
	float fogColorParam = min(VSFogFarColor.w,
		pow(saturate(length(worldViewPos.xyz) * VSFogParam.y - VSFogParam.x), NormalsScale.w));
	vsout.FogParam.xyz = lerp(VSFogNearColor.xyz, VSFogFarColor.xyz, fogColorParam);
	vsout.FogParam.w = fogColorParam;

	vsout.WPosition.xyz = worldPos.xyz;
	vsout.WPosition.w = length(worldPos.xyz);

#			if defined(LOD)
	float4 posAdjust =
		ObjectUV.x ? 0.0 : (QPosAdjust[eyeIndex].xyxy + worldPos.xyxy) / NormalsScale.xxyy;

	vsout.TexCoord1.xyzw = NormalsScroll0 + posAdjust;
#			else
#				if !defined(SPECULAR) || (NUM_SPECULAR_LIGHTS == 0)
	vsout.MPosition.xyzw = inputPosition.xyzw;
#				endif

	float2 posAdjust = worldPos.xy + QPosAdjust[eyeIndex].xy;

	float2 scrollAdjust1 = posAdjust / NormalsScale.xx;
	float2 scrollAdjust2 = posAdjust / NormalsScale.yy;
	float2 scrollAdjust3 = posAdjust / NormalsScale.zz;

#				if !(defined(FLOWMAP) && (defined(REFRACTIONS) || defined(BLEND_NORMALS) || defined(DEPTH) || NUM_SPECULAR_LIGHTS == 0))
#					if defined(NORMAL_TEXCOORD)
	float3 normalsScale = 0.001 * NormalsScale.xyz;
	if (ObjectUV.x) {
		scrollAdjust1 = input.TexCoord0.xy / normalsScale.xx;
		scrollAdjust2 = input.TexCoord0.xy / normalsScale.yy;
		scrollAdjust3 = input.TexCoord0.xy / normalsScale.zz;
	}
#					else
	if (ObjectUV.x) {
		scrollAdjust1 = 0.0;
		scrollAdjust2 = 0.0;
		scrollAdjust3 = 0.0;
	}
#					endif
#				endif

	vsout.TexCoord1 = 0.0;
	vsout.TexCoord2 = 0.0;
#				if defined(FLOWMAP)
#					if !(((defined(SPECULAR) || NUM_SPECULAR_LIGHTS == 0) || (defined(UNDERWATER) && defined(REFRACTIONS))) && !defined(NORMAL_TEXCOORD))
#						if defined(BLEND_NORMALS)
	vsout.TexCoord1.xy = NormalsScroll0.xy + scrollAdjust1;
	vsout.TexCoord1.zw = NormalsScroll0.zw + scrollAdjust2;
	vsout.TexCoord2.xy = NormalsScroll1.xy + scrollAdjust3;
#						else
	vsout.TexCoord1.xy = NormalsScroll0.xy + scrollAdjust1;
	vsout.TexCoord1.zw = 0.0;
	vsout.TexCoord2.xy = 0.0;
#						endif
#					endif
#					if !defined(NORMAL_TEXCOORD)
	vsout.TexCoord3 = 0.0;
#					elif defined(WADING)
	vsout.TexCoord2.zw = ((-0.5 + input.TexCoord0.xy) * 0.1 + CellTexCoordOffset.xy) +
	                     float2(CellTexCoordOffset.z, -CellTexCoordOffset.w + ObjectUV.x) / ObjectUV.xx;
	vsout.TexCoord3.xy = -0.25 + (input.TexCoord0.xy * 0.5 + ObjectUV.yz);
	vsout.TexCoord3.zw = input.TexCoord0.xy;
#					elif (defined(REFRACTIONS) || NUM_SPECULAR_LIGHTS == 0 || defined(BLEND_NORMALS))
	vsout.TexCoord2.zw = (CellTexCoordOffset.xy + input.TexCoord0.xy) / ObjectUV.xx;
	vsout.TexCoord3.xy = (CellTexCoordOffset.zw + input.TexCoord0.xy);
	vsout.TexCoord3.zw = input.TexCoord0.xy;
#					endif
	vsout.TexCoord4 = ObjectUV.x;
#				else
	vsout.TexCoord1.xy = NormalsScroll0.xy + scrollAdjust1;
	vsout.TexCoord1.zw = NormalsScroll0.zw + scrollAdjust2;
	vsout.TexCoord2.xy = NormalsScroll1.xy + scrollAdjust3;
	vsout.TexCoord2.z = worldViewPos.w;
	vsout.TexCoord2.w = 0;
#					if (defined(WADING) || (defined(VERTEX_ALPHA_DEPTH) && defined(VC)))
	vsout.TexCoord3 = 0.0;
#						if (defined(NORMAL_TEXCOORD) && ((!defined(BLEND_NORMALS) && !defined(VERTEX_ALPHA_DEPTH)) || defined(WADING)))
	vsout.TexCoord3.xy = input.TexCoord0;
#						endif
#						if defined(VERTEX_ALPHA_DEPTH) && defined(VC)
	vsout.TexCoord3.z = input.Color.w;
#						endif
#					endif
#				endif
#			endif
#		endif

#		ifdef VR
	Stereo::VR_OUTPUT VRout = Stereo::GetVRVSOutput(vsout.HPosition, eyeIndex);
	vsout.HPosition = VRout.VRPosition;
	vsout.ClipDistance.x = VRout.ClipDistance;
	vsout.CullDistance.x = VRout.CullDistance;
#		endif  // VR
	return vsout;
}

#	endif

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
#	if defined(UNDERWATER) || defined(SIMPLE) || defined(LOD) || defined(SPECULAR)
	float4 Lighting : SV_Target0;
#	endif

#	if defined(STENCIL)
	float4 WaterMask : SV_Target0;
	float2 MotionVector : SV_Target1;
#	endif
};

#	ifdef PSHADER

SamplerState ReflectionSampler : register(s0);
SamplerState RefractionSampler : register(s1);
SamplerState DisplacementSampler : register(s2);
SamplerState CubeMapSampler : register(s3);
SamplerState Normals01Sampler : register(s4);
SamplerState Normals02Sampler : register(s5);
SamplerState Normals03Sampler : register(s6);
SamplerState DepthSampler : register(s7);
SamplerState FlowMapSampler : register(s8);
SamplerState FlowMapNormalsSampler : register(s9);
SamplerState SSRReflectionSampler : register(s10);
SamplerState RawSSRReflectionSampler : register(s11);

Texture2D<float4> ReflectionTex : register(t0);
Texture2D<float4> RefractionTex : register(t1);
Texture2D<float4> DisplacementTex : register(t2);
TextureCube<float4> CubeMapTex : register(t3);
Texture2D<float4> Normals01Tex : register(t4);
Texture2D<float4> Normals02Tex : register(t5);
Texture2D<float4> Normals03Tex : register(t6);
Texture2D<float4> DepthTex : register(t7);
Texture2D<float4> FlowMapTex : register(t8);
Texture2D<float4> FlowMapNormalsTex : register(t9);
Texture2D<float4> SSRReflectionTex : register(t10);
Texture2D<float4> RawSSRReflectionTex : register(t11);

cbuffer PerTechnique : register(b0)
{
#		if !defined(VR)
	float4 VPOSOffset : packoffset(c0);    // inverse main render target width and height in xy, 0 in zw
	float4 PosAdjust[1] : packoffset(c1);  // inverse framebuffer range in w
	float4 CameraDataWater : packoffset(c2);
	float4 SunDir : packoffset(c3);
	float4 SunColor : packoffset(c4);
#		else
	float4 VPOSOffset : packoffset(c0);    // inverse main render target width and height in xy, 0 in zw
	float4 PosAdjust[2] : packoffset(c1);  // inverse framebuffer range in w
	float4 CameraDataWater : packoffset(c3);
	float4 SunDir : packoffset(c4);
	float4 SunColor : packoffset(c5);
#		endif
}

cbuffer PerMaterial : register(b1)
{
	float4 ShallowColor : packoffset(c0);
	float4 DeepColor : packoffset(c1);
	float4 ReflectionColor : packoffset(c2);
	float4 FresnelRI : packoffset(c3);    // Fresnel amount in x, specular power in z
	float4 BlendRadius : packoffset(c4);  // flowmap scale in y, specular radius in z
	float4 VarAmounts : packoffset(c5);   // Sun specular power in x, reflection amount in y, alpha in z, refraction magnitude in w
	float4 NormalsAmplitude : packoffset(c6);
	float4 WaterParams : packoffset(c7);   // noise falloff in x, reflection magnitude in y, sun sparkle power in z, framebuffer range in w
	float4 FogNearColor : packoffset(c8);  // above water fog amount in w
	float4 FogFarColor : packoffset(c9);
	float4 FogParam : packoffset(c10);      // above water fog distance far in z, above water fog range in w
	float4 DepthControl : packoffset(c11);  // depth reflections factor in x, depth refractions factor in y, depth normals factor in z, depth specular lighting factor in w
	float4 SSRParams : packoffset(c12);     // fWaterSSRIntensity in x, fWaterSSRBlurAmount in y, inverse main render target width and height in zw
	float4 SSRParams2 : packoffset(c13);    // fWaterSSRNormalPerturbationScale in x
}

cbuffer PerGeometry : register(b2)
{
#		if !defined(VR)
	float4x4 TextureProj[1] : packoffset(c0);
	float4 ReflectPlane[1] : packoffset(c4);
	float4 ProjData : packoffset(c5);
	float4 LightPos[8] : packoffset(c6);
	float4 LightColor[8] : packoffset(c14);
#		else
	float4x4 TextureProj[2] : packoffset(c0);
	float4 ReflectPlane[2] : packoffset(c8);
	float4 ProjData : packoffset(c10);
	float4 LightPos[8] : packoffset(c11);
	float4 LightColor[8] : packoffset(c19);
#		endif  //VR
}

#		if defined(VR)
/**
Calculates the depthMultiplier as used in Water.hlsl

VR appears to require use of CameraProjInverse and does not use ProjData
@param uv UV coords to convert
@param depth The calculated depth
@param eyeIndex The eyeIndex; 0 is left, 1 is right
@returns depthMultiplier
*/
float CalculateDepthMultFromUV(float2 uv, float depth, uint eyeIndex = 0)
{
	float4 temp;
	temp.xy = (uv * 2 - 1);
	temp.z = depth;
	temp.w = 1;
	temp = mul(FrameBuffer::CameraProjInverse[eyeIndex], temp.xyzw);
	temp.xyz /= temp.w;
	return length(temp.xyz);
}
#		endif  // VR

#		define SampColorSampler Normals01Sampler
#		define LinearSampler Normals01Sampler

#		if defined(TERRAIN_SHADOWS)
#			include "TerrainShadows/TerrainShadows.hlsli"
#		endif

#		if defined(SKYLIGHTING)
#			include "Skylighting/Skylighting.hlsli"
#		endif

#		if defined(CLOUD_SHADOWS)
#			include "CloudShadows/CloudShadows.hlsli"
#		endif

#		if defined(EXP_HEIGHT_FOG)
#			include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#		endif

#		if defined(PHYSICAL_SKY) && (defined(SIMPLE) || defined(LOD) || defined(SPECULAR)) && !defined(UNDERWATER)
#			include "PhysicalSky/Common.hlsli"
// (47b) Sky Fixes: PhysicalSky::NightFlags bit 5, named here (SharedData.hlsli untouched). The water surface gets the
// physical sky's aerial perspective (distant haze) the way forward Lighting does, right after its fog.
static const uint kWaterAerialPerspectiveFlag = (1 << 5);
// (49h) PhysicalSky::NightFlags bit 8: "Sun Highlight on Water Follows the Atmosphere".
static const uint kWaterSunTransmittanceFlag = (1 << 8);

float3 ApplyWaterAerialPerspective(float3 a_color, float3 a_positionWS, float2 a_pxCoord, float a_weatherFogAmount)
{
	[branch] if (SharedData::physSkyData.enabled && (SharedData::physSkyNightData.Flags & kWaterAerialPerspectiveFlag) &&
				 (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld))
	{
		float4 apSample = PhysSky::SampleAp(normalize(a_positionWS), a_pxCoord, length(a_positionWS), SampColorSampler);
#			if defined(EXP_HEIGHT_FOG)
		[branch] if (a_weatherFogAmount > 0.0)  // what the game's fog covers loses its haze, as in Lighting
			apSample = ExponentialHeightFog::ScaleAerialPerspective(apSample, a_weatherFogAmount);
#			endif
		a_color = a_color * apSample.w + apSample.xyz;
	}
	return a_color;
}
#		endif

#		include "Common/ShadowSampling.hlsli"

// (W1) Water body (F11 > Water > Water Effects > Water Body / Ripples and Flow): runtime switches as bits 24-30 of the existing
// SharedData::Batch39Flags word (Batch39Engine::ShaderFlag::W1*, set by WaterEffects; SharedData.hlsli untouched). Every bit 0 = 54o.
// W1_FORCE_OLD / W1_RUNTIME_ZERO_PROOF exist only for the offline proofs that the old paths compile byte for byte as before (never
// defined by the game): the first with the word replaced by 0, the second with the runtime word and only bits 24-30 known clear.
static const uint kW1BodyShadowFlag = (1u << 24);  // the water body takes the sun shadow and the sky occlusion
static const uint kW1AbsorptionFlag = (1u << 25);  // per-channel Beer-Lambert absorption + in-scatter, deep-water fallback without depth
static const uint kW1RefractionFlag = (1u << 26);  // refraction offset scaled by water depth, clamped to the rendered area (#3377)
static const uint kW1RipplesFlag = (1u << 27);     // the engine's wading/splash ripples: stronger, keep the surface detail
static const uint kW1FlowMipFlag = (1u << 28);     // flowing water: mip level from the unrotated UVs (official #2644)
static const uint kW1ShoreFoamFlag = (1u << 29);   // thin shore / contact foam band
static const uint kW1RapidsFlag = (1u << 30);      // white water on fast flow

uint W1Flags()
{
#		if defined(W1_FORCE_OLD)
	return 0u;
#		elif defined(W1_RUNTIME_ZERO_PROOF)
	return SharedData::Batch39Flags & 0x80FFFFFFu;  // proof only: the runtime word with bits 24-30 (the W1 switches) clear
#		else
	return SharedData::Batch39Flags;
#		endif
}

#		if defined(SIMPLE) || defined(UNDERWATER) || defined(LOD) || defined(SPECULAR)
#			if defined(FLOWMAP)

/**
 * Structure containing complete flowmap information
 */
struct FlowmapData
{
	float4 color;       // Raw flowmap color (R=flow_x, G=flow_y, B=flow_strength, A=flow_mask)
	float2 flowVector;  // Flow vector (coordinate space depends on source function)
};

/**
 * Gets raw flowmap data before UV-space coordinate transformation
 *
 * @param input Pixel shader input containing texture coordinates
 * @param uvShift UV offset for sampling the flowmap texture
 * @return FlowmapData with raw components:
 *         - color: Raw flowmap texture sample (RG=rotation, B=strength, A=mask)
 *         - flowVector: Base flow vector before any coordinate transformation
 *                      Ready for direct application of rotation matrix for world positioning
 *
 * @details This function provides flowmap data in its original coordinate space, suitable
 *          for world-space positioning effects (like ripple movement). The flowVector has
 *          NOT been transformed for UV-space normal sampling - that transformation is only
 *          applied in GetFlowmapDataUV() which uses transpose for UV coordinate perturbation.
 *
 *          Use this function when you need to apply the rotation matrix directly for
 *          world-space effects without needing to reverse any existing transformations.
 *
 * @see GetFlowmapDataUV() for UV-space normal sampling (applies transpose transformation)
 */
/// (W1) The decode of one flowmap sample (shared by the game's sampled path and W1's foam, which reads mip 0 inside flow control).
FlowmapData DecodeFlowmapTextureSpace(PS_INPUT input, float4 a_color)
{
	FlowmapData data;
	data.color = a_color;
	data.flowVector = (64 * input.TexCoord3.xy) * sqrt(1.01 - data.color.z);
	// NOTE: flowVector is NOT transformed yet - this is the raw vector before rotation matrix
	return data;
}

FlowmapData GetFlowmapDataTextureSpace(PS_INPUT input, float2 uvShift)
{
	return DecodeFlowmapTextureSpace(input, FlowMapTex.Sample(FlowMapSampler, input.TexCoord2.zw + uvShift));
}
/**
 * Samples flowmap texture and calculates UV-space flow data for texture sampling
 *
 * @param input Pixel shader input containing texture coordinates and world position data
 * @param uvShift UV offset for sampling the flowmap texture (used for animation/variation)
 * @return FlowmapData Complete flowmap information with UV-space flow vector
 *
 * @details This function:
 *          - Samples the flowmap texture at the specified UV coordinates
 *          - Decodes flow direction from RG channels (remapped from [0,1] to [-1,1])
 *          - Calculates flow strength using the blue channel with sqrt falloff
 *          - Applies transpose rotation matrix to transform flow direction to UV space
 *          - Scales flow vector by world position and strength factors
 *
 * @note Flowmap format:
 *       - Red channel: Flow direction X component (0.5 = no flow, 0/1 = negative/positive flow)
 *       - Green channel: Flow direction Y component (0.5 = no flow, 0/1 = negative/positive flow)
 *       - Blue channel: Flow strength (0 = no flow, 1 = maximum flow)
 *       - Alpha channel: Flow mask/intensity multiplier
 */
/// (W1) The UV-space rotation of decoded flowmap data (shared as above).
FlowmapData RotateFlowmapToUV(FlowmapData data)
{
	float2 flowSinCos = data.color.xy * 2 - 1;
	float2x2 flowRotationMatrix = float2x2(flowSinCos.x, flowSinCos.y, -flowSinCos.y, flowSinCos.x);
	data.flowVector = mul(transpose(flowRotationMatrix), data.flowVector);
	return data;
}

FlowmapData GetFlowmapDataUV(PS_INPUT input, float2 uvShift)
{
	return RotateFlowmapToUV(GetFlowmapDataTextureSpace(input, uvShift));
}

/**
 * Generates flowmap-based normal perturbation for water surface
 *
 * @param input Pixel shader input containing texture coordinates and world position
 * @param uvShift UV offset for flowmap sampling (used for animation phases)
 * @param multiplier Intensity multiplier for the flow effect
 * @param offset Base UV offset for the normal texture sampling
 * @return float3 Normal perturbation (XY=normal offset, Z=flow strength mask)
 *
 * @details This function uses flowmap data to:
 *          - Calculate flow-displaced UV coordinates for normal texture sampling
 *          - Apply flow-based animation to water normal textures
 *          - Return both the normal perturbation and flow strength information
 *
 * @note The returned Z component contains the original flowmap strength value
 *       which can be used for blending between flow and non-flow normals
 */
float3 GetFlowmapNormal(PS_INPUT input, float2 uvShift, float multiplier, float offset, float2 a_baseDx, float2 a_baseDy)
{
	FlowmapData flowData = GetFlowmapDataUV(input, uvShift);
	float2 uv = offset + (flowData.flowVector - float2(multiplier * ((0.001 * ReflectionColor.w) * flowData.color.w), 0));
	float2 flowNormal;
	// (W1, official #2644) "Flowing Water: Sharp, Stable Normals": the flow-rotated UV changes direction from one flowmap texel to the
	// next, so its screen derivatives (the hardware's mip choice) jump there: shimmer and blurry patches. The mip level comes from the
	// continuous, unrotated UV (a_baseDx / a_baseDy = derivatives of 64 x TexCoord3), scaled like flowVector (sqrt(1.01 - B)) and
	// by the game's mip bias. Off: the hardware's choice from the rotated UV, as before.
	if (W1Flags() & kW1FlowMipFlag) {
		const float mipScale = exp2(SharedData::MipBias) * sqrt(1.01 - flowData.color.z);
		flowNormal = FlowMapNormalsTex.SampleGrad(FlowMapNormalsSampler, uv, a_baseDx * mipScale, a_baseDy * mipScale).xy;
	} else {
		flowNormal = FlowMapNormalsTex.SampleBias(FlowMapNormalsSampler, uv, SharedData::MipBias).xy;
	}
	return float3(flowNormal, flowData.color.z);
}

/// (W1) Shore Foam / Rapids White Water on flowing water: the flow-advected UV of one of GetWaterNormal's four flowmap phases (the
/// same UV the flow normals are read at), so the foam pattern drifts exactly with the flow normals (Vlachos 2010, flowing colour maps).
float2 W1FlowmapPhaseUV(PS_INPUT input, float2 uvShift, float multiplier, float offset, out float4 a_flowColor)
{
	FlowmapData flowData = RotateFlowmapToUV(DecodeFlowmapTextureSpace(input, FlowMapTex.SampleLevel(FlowMapSampler, input.TexCoord2.zw + uvShift, 0)));
	a_flowColor = flowData.color;
	return offset + (flowData.flowVector - float2(multiplier * ((0.001 * ReflectionColor.w) * flowData.color.w), 0));
}

/**
 * Gets flowmap data with world-space flow vector for positioning effects
 *
 * @param input Pixel shader input containing texture coordinates
 * @param uvShift UV offset for flowmap sampling (used for animation phases)
 * @return FlowmapData Complete flowmap information with world-space flow vector
 *
 * @details This function:
 *          - Samples raw flowmap data (before UV-space transformations)
 *          - Decodes flow direction from flowmap RG channels
 *          - Applies component-wise directional transformation
 *          - Returns complete flowmap data with world-space flow vector
 *
 * @note Use this for effects that need to move with water current (ripples, debris, foam, etc.)
 *       For UV-space normal sampling, use GetFlowmapDataUV() instead
 */
FlowmapData GetFlowmapDataWorldSpace(PS_INPUT input, float2 uvShift)
{
	FlowmapData data = GetFlowmapDataTextureSpace(input, uvShift);
	float2 flowDirection = -(data.color.xy * 2 - 1);    // Decode direction with 180° correction
	data.flowVector = data.flowVector * flowDirection;  // Transform to world space
	return data;
}

/**
 * Converts existing texture-space flowmap data to world-space (avoids duplicate sampling)
 *
 * @param textureSpaceData FlowmapData from GetFlowmapDataTextureSpace()
 * @return FlowmapData Complete flowmap data with world-space flow vector
 *
 * @note Use this overload when you already have texture-space flowmap data to avoid duplicate texture sampling
 */
FlowmapData GetFlowmapDataWorldSpace(FlowmapData textureSpaceData)
{
	FlowmapData data = textureSpaceData;
	float2 flowDirection = -(data.color.xy * 2 - 1);    // Decode direction with 180° correction
	data.flowVector = data.flowVector * flowDirection;  // Transform to world space
	return data;
}
#			endif

#			if defined(LOD)
#				undef WATER_EFFECTS
#				undef WETNESS_EFFECTS
#			endif

#			if defined(WATER_EFFECTS) && !defined(VC)
#				define WATER_PARALLAX
#				include "WaterEffects/WaterParallax.hlsli"
#			endif

#			if defined(DYNAMIC_CUBEMAPS)
#				include "DynamicCubemaps/DynamicCubemaps.hlsli"
#			endif
// (53e) Water Reflection Chain: Dynamic Cubemaps' capture for "Choose Cubemap by Parallax" (t115-t117, bound only while the chain is on).
#			include "Common/WaterReflectionCapture.hlsli"

#			if defined(WETNESS_EFFECTS)
#				include "WetnessEffects/WetnessEffects.hlsli"
#			endif

// (W1) Water body helpers (absorption mapping, foam noise); water only, not included by Lighting.
#			include "Common/WaterBody.hlsli"

static const float kW1RippleGain = 2.0;  // (W1) "Ripples: Stronger": x the slope the game's ripple simulation encodes

// Structure to return both normal and ripple/splash color information
struct WaterNormalData
{
	float3 normal;
	float4 rippleInfo;  // xyz = scaled ripple normal (normalized normal * intensity), w = splash effect intensity
};

WaterNormalData GetWaterNormal(PS_INPUT input, float distanceFactor, float normalsDepthFactor, float3 viewDirection, float depth, uint eyeIndex)
{
	WaterNormalData result;
	result.rippleInfo = float4(0, 0, 0, 0);
	float3 normalScalesRcp = rcp(input.NormalsScale.xyz);

#			if defined(WATER_PARALLAX)
	float2 parallaxOffset = WaterEffects::GetParallaxOffset(input, normalScalesRcp);
#			endif

#			if defined(FLOWMAP)
	float2 normalMul =
		0.5 + -(-0.5 + abs(frac(input.TexCoord2.zw * (64 * input.TexCoord4)) * 2 - 1));
	float uvShift = 1 / (128 * input.TexCoord4);

	// (W1, #2644) One mip footprint for all four phases: the derivatives of the unrotated flow UV (same scale as flowVector).
	const float2 w1FlowBaseUV = 64 * input.TexCoord3.xy;
	const float2 w1FlowBaseDx = ddx(w1FlowBaseUV);
	const float2 w1FlowBaseDy = ddy(w1FlowBaseUV);
	float3 flowmapNormal0 = GetFlowmapNormal(input, uvShift.xx, 9.92, 0, w1FlowBaseDx, w1FlowBaseDy);
	float3 flowmapNormal1 = GetFlowmapNormal(input, float2(0, uvShift), 10.64, 0.27, w1FlowBaseDx, w1FlowBaseDy);
	float3 flowmapNormal2 = GetFlowmapNormal(input, 0.0.xx, 8, 0, w1FlowBaseDx, w1FlowBaseDy);
	float3 flowmapNormal3 = GetFlowmapNormal(input, float2(uvShift, 0), 8.48, 0.62, w1FlowBaseDx, w1FlowBaseDy);

	float2 flowmapNormalWeighted =
		normalMul.y * (normalMul.x * flowmapNormal2.xy + (1 - normalMul.x) * flowmapNormal3.xy) +
		(1 - normalMul.y) *
			(normalMul.x * flowmapNormal1.xy + (1 - normalMul.x) * flowmapNormal0.xy);
	float2 flowmapDenominator = sqrt(normalMul * normalMul + (1 - normalMul) * (1 - normalMul));
	float3 flowmapNormal =
		float3(((-0.5 + flowmapNormalWeighted) / (flowmapDenominator.x * flowmapDenominator.y)) *
				   max(0.4, normalsDepthFactor),
			0);
	flowmapNormal.z =
		sqrt(1 - flowmapNormal.x * flowmapNormal.x - flowmapNormal.y * flowmapNormal.y);
#			endif

#			if defined(WATER_PARALLAX)
	float3 normals1 = Normals01Tex.SampleBias(Normals01Sampler, input.TexCoord1.xy + parallaxOffset.xy * normalScalesRcp.x, SharedData::MipBias).xyz * 2.0 + float3(-1, -1, -2);
#			else
	float3 normals1 = Normals01Tex.SampleBias(Normals01Sampler, input.TexCoord1.xy, SharedData::MipBias).xyz * 2.0 + float3(-1, -1, -2);
#			endif

#			if defined(FLOWMAP) && !defined(BLEND_NORMALS)
#				ifdef DISABLE_FLOWMAP_NORMALS
	// FLOWMAP NORMALS DISABLED: Using only base normals (flow system still active for ripples/splashes)
	float3 finalNormal = normalize(normals1 + float3(0, 0, 1));
#				else
	// FLOWMAP NORMALS ENABLED: Blending flow-based normals with base normals
	float3 finalNormal = normalize(lerp(normals1 + float3(0, 0, 1), flowmapNormal, distanceFactor));
#				endif
#			elif !defined(LOD)

#				if defined(WATER_PARALLAX)
	float3 normals2 = Normals02Tex.SampleBias(Normals02Sampler, input.TexCoord1.zw + parallaxOffset.xy * normalScalesRcp.y, SharedData::MipBias).xyz * 2.0 - 1.0;
	float3 normals3 = Normals03Tex.SampleBias(Normals03Sampler, input.TexCoord2.xy + parallaxOffset.xy * normalScalesRcp.z, SharedData::MipBias).xyz * 2.0 - 1.0;
#				else
	float3 normals2 = Normals02Tex.SampleBias(Normals02Sampler, input.TexCoord1.zw, SharedData::MipBias).xyz * 2.0 - 1.0;
	float3 normals3 = Normals03Tex.SampleBias(Normals03Sampler, input.TexCoord2.xy, SharedData::MipBias).xyz * 2.0 - 1.0;
#				endif

	float3 blendedNormal = normalize(float3(0, 0, 1) + NormalsAmplitude.x * normals1 +
									 NormalsAmplitude.y * normals2 + NormalsAmplitude.z * normals3);
#				if defined(UNDERWATER)
	float3 finalNormal = blendedNormal;
#				else
	float3 finalNormal = normalize(lerp(float3(0, 0, 1), blendedNormal, normalsDepthFactor));
#				endif

#				if defined(FLOWMAP)
	float normalBlendFactor =
		normalMul.y * ((1 - normalMul.x) * flowmapNormal3.z + normalMul.x * flowmapNormal2.z) +
		(1 - normalMul.y) * (normalMul.x * flowmapNormal1.z + (1 - normalMul.x) * flowmapNormal0.z);
	finalNormal = normalize(lerp(normals1 + float3(0, 0, 1), normalize(lerp(finalNormal, flowmapNormal, normalBlendFactor)), distanceFactor));
#				endif
#			else
	float3 finalNormal =
		normalize(float3(0, 0, 1) + NormalsAmplitude.xxx * normals1);
#			endif

#			if defined(WADING)
#				if defined(FLOWMAP)
	float2 displacementUv = input.TexCoord3.zw;
#				else
	float2 displacementUv = input.TexCoord3.xy;
#				endif
	float3 displacement = normalize(float3(NormalsAmplitude.w * (-0.5 + DisplacementTex.Sample(DisplacementSampler, displacementUv).zw),
		0.04));
#				if defined(WETNESS_EFFECTS)
	[branch] if (W1Flags() & kW1RipplesFlag)
	{
		// (W1) "Ripples: Stronger, Keep Surface Detail": the game's own ripple simulation (ISWaterDisplacement: wading actors,
		// TESWaterSystem::AddRipple splashes, rain) gives the slope of its height field. Before, its normal replaced the water's
		// normal by the ripple's steepness (lerp by displacement.z), so faint rings were invisible and strong ones flattened the
		// surface detail. Now the ripple slope is doubled and the water's detail normal is reoriented onto the ripple normal with
		// Wetness Effects' ReorientNormal (Barre-Brisebois & Hill 2012, "Blending in Detail"; the one definition, the raindrops' blend).
		// Without Wetness Effects the switch has no blend to use: the old path runs (the menu says so).
		const float2 w1RippleSlope = kW1RippleGain * displacement.xy / max(displacement.z, 1e-3);
		finalNormal = normalize(WetnessEffects::ReorientNormal(normalize(float3(w1RippleSlope, 1.0)), finalNormal));
	}
	else
#				endif
	{
		finalNormal = lerp(displacement, finalNormal, displacement.z);
	}
#			endif

#			if defined(WETNESS_EFFECTS)
	// Wetness Effects Debug System:
	// DEBUG_WETNESS_EFFECTS Color Legend:
	// - BRIGHT MAGENTA: Ripples, BRIGHT GREEN: Splashes, CYAN: Both effects
	const bool inWorld = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld);
#				if defined(SKYLIGHTING)
#					if defined(VR)
	float3 positionMSSkylight = input.WPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz - FrameBuffer::CameraPosAdjust[0].xyz;
#					else
	float3 positionMSSkylight = input.WPosition.xyz;
#					endif
	sh2 skylightingSH = Skylighting::sample(SharedData::skylightingSettings, Skylighting::SkylightingProbeArray, Skylighting::stbn_vec3_2Dx1D_128x128x64, input.HPosition.xy, positionMSSkylight, float3(0, 0, 1));
	float skylighting = SphericalHarmonics::Unproject(skylightingSH, float3(0, 0, 1));

	float wetnessOcclusion = inWorld ? pow(saturate(skylighting), 2) : 0;
#				else
	float wetnessOcclusion = inWorld;
#				endif

	float4 raindropInfo = float4(0, 0, 1, 0);
	float maxRainDropDistance = SharedData::wetnessEffectsSettings.RaindropFxRange * SharedData::wetnessEffectsSettings.RaindropFxRange * 3;
	float rainDropDistance = dot(input.WPosition, input.WPosition);
	float distanceFadeout = saturate((1 - saturate(rainDropDistance / maxRainDropDistance)) * 3);
	if (finalNormal.z > 0 && SharedData::wetnessEffectsSettings.Raining > 0.0f && SharedData::wetnessEffectsSettings.EnableRaindropFx &&
		(rainDropDistance < maxRainDropDistance) && wetnessOcclusion > 0.05) {
		float rippleStrengthModifier = (wetnessOcclusion * wetnessOcclusion) * distanceFadeout;
		float3 rippleWPosition = input.WPosition.xyz + finalNormal * 16;
#				if defined(WATER_PARALLAX)
		rippleWPosition.xy += parallaxOffset;
#				endif
#				if defined(FLOWMAP)
		// Flow-following ripple enhancement: Makes raindrops follow water current
		FlowmapData worldFlowData = GetFlowmapDataWorldSpace(input, float2(0, 0));

		// Calculate flow-aware ripple offset using centralized timing logic
		// Parameters: avgFlowmapMultiplier=9.26 (average of GetWaterNormal flowmap normal multipliers: 9.92, 10.64, 8, 8.48)
		// uvToWorldScale=0.125 (1/8 - relates to 64× texture coordinate scaling factor)
		float2 flowOffset = WetnessEffects::GetFlowAwareRippleOffset(
			worldFlowData.flowVector,
			worldFlowData.color.w,      // Flow strength from flowmap alpha
			0.001 * ReflectionColor.w,  // Reflection timing scale (matches GetFlowmapNormal)
			9.26,                       // Average flowmap normal multiplier
			0.125                       // UV-to-world scale factor (1/8)
		);

		rippleWPosition.xy += flowOffset;
#				endif
		raindropInfo = WetnessEffects::GetRainDrops(rippleWPosition + FrameBuffer::CameraPosAdjust[eyeIndex].xyz, SharedData::wetnessEffectsSettings.Time, finalNormal, rippleStrengthModifier);

		// Calculate ripple and splash color intensities
		float rippleIntensity = length(raindropInfo.xy) * rippleStrengthModifier;
		float splashIntensity = raindropInfo.w * distanceFadeout;

		// Store ripple and splash information for color effects
		result.rippleInfo.xyz = raindropInfo.xyz * rippleIntensity;
		result.rippleInfo.w = splashIntensity;
	}
	float3 rippleNormal = normalize(raindropInfo.xyz);
	finalNormal = WetnessEffects::ReorientNormal(rippleNormal, finalNormal);
#			endif

	result.normal = finalNormal;
	return result;
}

// (52f) Water reflections (F11 > Water > Water Effects > Water Reflections; Batch39Engine::ShaderFlag::WaterRefl*): runtime
// switches as bits of the existing SharedData::Batch39Flags word, named here (SharedData.hlsli untouched). Every bit 0 = 52e.
static const uint kWaterReflFogFlag = (1u << 7);       // Fog in Water Reflections
static const uint kWaterReflSSRTFlag = (1u << 8);      // Tracer = SSRT (ISReflectionsRayTracing.hlsl); here: the blurred SSR texture is read
static const uint kWaterReflFadeShift = 10u;           // 2 bits, Angle Fade: 0 Vanilla 45 deg, 1 Upstream, 2 Fresnel Only
static const uint kWaterReflDebugFlag = (1u << 12);    // debug view "Water Reflection Source"
static const uint kWaterReflBlurValidFlag = (1u << 13);  // the engine bound a blurred SSR texture (t10) last frame

uint WaterReflFlags()
{
	return SharedData::Batch39Flags;
}

// (52f) Debug view "Water Reflection Source": GetWaterSpecularColor leaves the source colour here (blue = cubemap, green = screen
// hit, cyan = sky hit, grey = the angle fade gives the screen reflection no weight; orange is reserved for a future ray-traced
// hit in the same slot); main() shows it instead of the water colour while the view is on.
static float3 gWaterReflDebugColor = float3(0.0, 0.0, 0.8);

// (53e) Water Reflection Chain: the debug view's cubemap colour, blue = Dynamic Cubemaps, purple = the engine cubemap, mixed by the
// engine cubemap's share (only while the chain is on; off: blue as in 53d).
static const float3 kWaterReflDebugEngineCube = float3(0.45, 0.0, 0.8);

bool WaterChainDebugActive()
{
	return (WaterCapture::Flags() & WaterCapture::kFlagChain) && (WaterReflFlags() & kWaterReflDebugFlag);
}

void WaterChainDebugCube(float a_engineWeight)
{
	// (53p) Reflection Owner: dynamic cubemap (not position-matched) blue / engine cube purple in the owner palette.
	gWaterReflDebugColor = WaterCapture::OwnerView() ? lerp(ReflectionOwner::kCube, ReflectionOwner::kEngineSky, a_engineWeight) :
	                                                   lerp(float3(0.0, 0.0, 0.8), kWaterReflDebugEngineCube, a_engineWeight);
}

#			if defined(DYNAMIC_CUBEMAPS) && !defined(VR)
/// (53e) "Choose Cubemap by Parallax" (+ interior fix): indoors the engine cubemap is never mixed in (non-VR; the engine draws no water
/// cubemap there, the VR branch already left it out). False while the switch / the chain is off (53d).
bool WaterChainSkipsEngineCube()
{
	return (WaterCapture::Flags() & (WaterCapture::kFlagParallax | WaterCapture::kFlagRTClean)) && (SharedData::InInterior || (Permutation::PixelShaderDescriptor & Permutation::WaterFlags::Interior));  // (53p) + the clean path
}

/// (53e) The engine cubemap's share of the cubemap fallback (non-VR, outdoors): by parallax with "Choose Cubemap by Parallax"
/// (WaterCapture::EngineWeight); off: 53d's lerp by water distance over 1024 units.
float WaterCubemapEngineWeight(PS_INPUT input, float3 R)
{
	return WaterCapture::EngineWeight(input.WPosition.xyz, R, WaterCapture::Flags());
}
#			endif

#			if defined(EXP_HEIGHT_FOG) && !defined(UNDERWATER)
/// (52g) Fog in Water Reflections: the cubemap fallback with the fog it has on screen (defined below, after the IBL include it needs).
/// a_dynamicCubemap / a_engineCubemap: the two cubemaps' colours in direction a_R, mixed by a_engineWeight as before.
float3 WaterReflectionFogMix(PS_INPUT input, float3 a_dynamicCubemap, float3 a_engineCubemap, float a_engineWeight, float3 a_R, uint eyeIndex);
#			endif

float3 GetWaterSpecularColor(PS_INPUT input, float3 normal, float3 viewDirection,
	float distanceFactor, float refractionsDepthFactor, uint eyeIndex = 0)
{
	if (Permutation::PixelShaderDescriptor & Permutation::WaterFlags::Reflections) {
		float3 finalSsrReflectionColor = 0.0.xxx;
		float ssrFraction = 0.0;
		float3 reflectionColor = 0.0.xxx;
		float3 R = reflect(viewDirection, WaterParams.y * normal + float3(0, 0, 1 - WaterParams.y));

		if (Permutation::PixelShaderDescriptor & Permutation::WaterFlags::Cubemap) {
#			if defined(DYNAMIC_CUBEMAPS)
#				if defined(SKYLIGHTING)

			float3 dynamicCubemap;
			if (SharedData::InInterior) {
				dynamicCubemap = DynamicCubemaps::EnvTexture.SampleLevel(CubeMapSampler, R, 0).xyz;
			} else {
#					if defined(VR)
				float3 positionMSSkylight = input.WPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz - FrameBuffer::CameraPosAdjust[0].xyz;
#					else
				float3 positionMSSkylight = input.WPosition.xyz;
#					endif

				sh2 skylighting = Skylighting::sample(SharedData::skylightingSettings, Skylighting::SkylightingProbeArray, Skylighting::stbn_vec3_2Dx1D_128x128x64, input.HPosition.xy, positionMSSkylight, R);
				sh2 specularLobe = SphericalHarmonics::FauxSpecularLobe(normal, -viewDirection, 0.0);

				float skylightingSpecular = SphericalHarmonics::FuncProductIntegral(skylighting, specularLobe);
				skylightingSpecular = lerp(1.0, skylightingSpecular, Skylighting::getFadeOutFactor(input.WPosition.xyz));
				skylightingSpecular = Skylighting::mixSpecular(SharedData::skylightingSettings, skylightingSpecular);

				float3 specularIrradiance = 1;

				if (skylightingSpecular < 1.0) {
					specularIrradiance = Color::IrradianceToLinear(DynamicCubemaps::EnvTexture.SampleLevel(CubeMapSampler, R, 0).xyz);
				}

				float3 specularIrradianceReflections = 1.0;

				if (skylightingSpecular > 0.0) {
					specularIrradianceReflections = Color::IrradianceToLinear(DynamicCubemaps::EnvReflectionsTexture.SampleLevel(CubeMapSampler, R, 0).xyz);
				}

				dynamicCubemap = Color::IrradianceToGamma(lerp(specularIrradiance, specularIrradianceReflections, skylightingSpecular));
			}
#				else
			float3 dynamicCubemap = DynamicCubemaps::EnvReflectionsTexture.SampleLevel(CubeMapSampler, R, 0);
#				endif
#				if !defined(VR)
			// (53j) "Off-screen Distant Reflections: Use Capture": the raw capture's colour where the finished cube dropped it (off screen, past
			// its keep band); the same colour feeds the mix, the hand-off branch and the fog mix below. Off / chain off: unchanged.
			dynamicCubemap.xyz = WaterCapture::DistantColor(dynamicCubemap.xyz, R);
#				endif

#				if defined(VR)
			// Reflection cubemap is incorrect for interiors in VR, ignore it
			// (batch 39, item 1) Hand-off: the engine cubemap is not drawn, Dynamic Cubemaps at every distance.
			if (Permutation::PixelShaderDescriptor & Permutation::WaterFlags::Interior || SharedData::HideSky || (SharedData::Batch39Flags & SharedData::Batch39Flag::WaterDynamicCubemapOnly))
				reflectionColor = dynamicCubemap.xyz;
			else
				reflectionColor = lerp(dynamicCubemap.xyz, CubeMapTex.SampleLevel(CubeMapSampler, R, 0).xyz, saturate(length(input.WPosition.xyz) / 1024.0));
#				else
			// (batch 39, item 1) Hand-off: the engine cubemap is not drawn, Dynamic Cubemaps at every distance.
			// (53e) Choose Cubemap by Parallax (+ interior fix): never the engine cubemap indoors (the engine draws none there; the VR
			// branch above already leaves it out), elsewhere its share by parallax (WaterCubemapEngineWeight; 53d's distance rule while off).
			if (SharedData::HideSky || (SharedData::Batch39Flags & SharedData::Batch39Flag::WaterDynamicCubemapOnly) || WaterChainSkipsEngineCube())
			{
				reflectionColor = dynamicCubemap.xyz;
				if (WaterChainDebugActive())
					WaterChainDebugCube(0.0);
			}
			else
			{
				reflectionColor = lerp(dynamicCubemap.xyz, CubeMapTex.SampleLevel(CubeMapSampler, R, 0).xyz, WaterCubemapEngineWeight(input, R));
				[branch] if (WaterChainDebugActive())
					WaterChainDebugCube(WaterCubemapEngineWeight(input, R));
			}
#				endif
#			else
			reflectionColor = CubeMapTex.SampleLevel(CubeMapSampler, R, 0).xyz;
			if (WaterChainDebugActive())
				WaterChainDebugCube(1.0);  // (53e) without Dynamic Cubemaps: the engine cubemap only
#			endif
#			if defined(EXP_HEIGHT_FOG) && !defined(UNDERWATER)
			// (52f) Fog in Water Reflections (not indoors: no sky, the room's cubemap is enclosed; only while the height fog runs,
			// the only case in which the image-space fog also covers the sky).
			// (52g) Each cubemap fogged as its texels look on screen (WaterReflectionFogMix); recomputes the mix above from the two colours.
			[branch] if ((WaterReflFlags() & kWaterReflFogFlag) && SharedData::exponentialHeightFogSettings.enabled && !SharedData::InInterior &&
						 !(Permutation::PixelShaderDescriptor & Permutation::WaterFlags::Interior))
			{
#				if defined(DYNAMIC_CUBEMAPS)
#					if defined(VR)
				const bool engineCubemapDrawn = !((Permutation::PixelShaderDescriptor & Permutation::WaterFlags::Interior) || SharedData::HideSky || (SharedData::Batch39Flags & SharedData::Batch39Flag::WaterDynamicCubemapOnly));
#					else
				const bool engineCubemapDrawn = !(SharedData::HideSky || (SharedData::Batch39Flags & SharedData::Batch39Flag::WaterDynamicCubemapOnly));
#					endif
#					if defined(VR)
				const float engineWeight = engineCubemapDrawn ? saturate(length(input.WPosition.xyz) / 1024.0) : 0.0;
#					else
				const float engineWeight = engineCubemapDrawn ? WaterCubemapEngineWeight(input, R) : 0.0;  // (53e) the same share as the mix above (never indoors here)
#					endif
				reflectionColor = WaterReflectionFogMix(input, dynamicCubemap.xyz, CubeMapTex.SampleLevel(CubeMapSampler, R, 0).xyz, engineWeight, R, eyeIndex);
#				else
				reflectionColor = WaterReflectionFogMix(input, reflectionColor, reflectionColor, 1.0, R, eyeIndex);
#				endif
			}
#			endif
		} else {
#			if !defined(LOD) && NUM_SPECULAR_LIGHTS == 0
			float4 reflectionNormalRaw = float4((VarAmounts.w * refractionsDepthFactor) * normal.xy + input.MPosition.xy, input.MPosition.z, 1);
#			else
			float4 reflectionNormalRaw = float4(VarAmounts.w * normal.xy, 0, 1);
#			endif

			float4 reflectionNormal = mul(transpose(TextureProj[eyeIndex]), reflectionNormalRaw);
			reflectionColor = ReflectionTex.SampleLevel(ReflectionSampler, reflectionNormal.xy / reflectionNormal.ww, 0).xyz;
		}

#			if !defined(LOD) && NUM_SPECULAR_LIGHTS == 0
		if (Permutation::PixelShaderDescriptor & Permutation::WaterFlags::Cubemap) {
			float pointingDirection = dot(viewDirection, R);
			float pointingAlignment = dot(reflect(viewDirection, float3(0, 0, 1)), R);
			float ssrAmount = min(pointingAlignment, pointingDirection);
			// (52f) Angle Fade. Vanilla 45 deg: the line above (flat water: cos 2x the downward view angle, 0.5 at 30 deg, 0 from
			// 45 deg). Upstream: jiayev's curve (compendium-clean Water.hlsl since ee5037eaf, 2026-08-01): sqrt of the same terms
			// remapped to [0, 1] (flat water: cos of the view angle, 0.87 at 30 deg, 0.71 at 45 deg, 0 straight down). Fresnel Only:
			// no extra fade (the Fresnel term of the water already leaves ~2% reflection looking straight down).
			const uint waterReflFlags = WaterReflFlags();
			const float upstreamSsrAmount = sqrt(min(pointingAlignment * 0.5 + 0.5, pointingDirection * 0.5 + 0.5));
			const uint waterReflFade = (waterReflFlags >> kWaterReflFadeShift) & 3u;
			[flatten] if (waterReflFade == 1u)
				ssrAmount = upstreamSsrAmount;
			else if (waterReflFade == 2u)
				ssrAmount = 1.0;
			if (SSRParams.x > 0.0 && ssrAmount > 0.0) {
				float2 ssrReflectionUv = ((FrameBuffer::DynamicResolutionParams2.xy * input.HPosition.xy) * SSRParams.zw) + 0.05 * normal.xy;
				float2 ssrReflectionUvDR = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(ssrReflectionUv);
				float4 ssrReflectionColorBlurred = RawSSRReflectionTex.Sample(RawSSRReflectionSampler, ssrReflectionUvDR);
				float4 ssrReflectionColorRaw = RawSSRReflectionTex.Sample(RawSSRReflectionSampler, ssrReflectionUvDR);
				float ssrBlurBlend = ssrAmount * 0.7;
				// (52f) Tracer = SSRT: "blurred" really is the blurred SSR texture (t10, unread before: both samples were the raw one),
				// and the blend follows the view angle (upstream curve) whatever the fade, so steep views stay sharp and grazing
				// ones soften as before. Only while the engine binds the blurred texture (else the raw one, as before).
				[branch] if ((waterReflFlags & kWaterReflSSRTFlag) && (waterReflFlags & kWaterReflBlurValidFlag))
				{
					ssrReflectionColorBlurred = SSRReflectionTex.Sample(SSRReflectionSampler, ssrReflectionUvDR);
					ssrBlurBlend = upstreamSsrAmount * 0.7;
				}
				float4 ssrReflectionColor = lerp(ssrReflectionColorBlurred, ssrReflectionColorRaw, ssrBlurBlend);

				finalSsrReflectionColor = max(0, ssrReflectionColor.xyz);
				ssrFraction = saturate(ssrReflectionColor.w * distanceFactor * ssrAmount);
			}
			// (52f) Debug view: the cubemap's blue under the screen reflection's own colour (green / cyan from the tracer) by its
			// weight; grey where the angle fade leaves the screen reflection nothing.
			// (53e) The cubemap's colour is blue / purple by the engine cubemap's share while the chain is on (WaterChainDebugCube).
			gWaterReflDebugColor = ssrAmount > 0.0 ? lerp(gWaterReflDebugColor, finalSsrReflectionColor, ssrFraction) : (WaterCapture::OwnerView() ? ReflectionOwner::kNone : float3(0.4, 0.4, 0.4));
		}
#			endif

		float3 finalReflectionColor = Color::IrradianceToGamma(lerp(Color::IrradianceToLinear(reflectionColor), Color::IrradianceToLinear(finalSsrReflectionColor), ssrFraction));
		return finalReflectionColor;
	}
	return ReflectionColor.xyz * VarAmounts.y;
}

float GetScreenDepthWater(float2 screenPosition, uint a_useVR = 0)
{
	float depth = DepthTex.Load(float3(screenPosition, 0)).x;
#			if defined(VR)  // VR appears to use hard coded values
	return depth * 1.01 + -0.01;
#			else
	return (CameraDataWater.w / (-depth * CameraDataWater.z + CameraDataWater.x));
#			endif
}

float3 GetLdotN(float3 normal)
{
#			if defined(UNDERWATER)
	return 1;
#			else
	if (Permutation::PixelShaderDescriptor & Permutation::WaterFlags::Interior)
		return 1;
	return saturate(dot(SunDir.xyz, normal));
#			endif
}

float GetFresnelValue(float3 normal, float3 viewDirection)
{
#			if defined(UNDERWATER)
	float3 actualNormal = -normal;
#			else
	float3 actualNormal = normal;
#			endif
	float viewAngle = 1 - saturate(dot(-viewDirection, actualNormal));
	return (1 - FresnelRI.x) * pow(viewAngle, 5) + FresnelRI.x;
}

struct DiffuseOutput
{
	float3 refractionColor;
	float3 refractionDiffuseColor;
	float depth;
	float refractionMul;
	float w1PathLength;  // (W1) unsaturated length of the (refracted) view ray under the water, game units; < 0: no measured depth
};

/// a_w1VerticalDepth / a_w1PathLength (W1): the water depth under this pixel and the unrefracted under-water ray length from main()
/// (unsaturated, game units; < 0 where the permutation has no measured depth). Unused while the W1 switches are off.
DiffuseOutput GetWaterDiffuseColor(PS_INPUT input, float3 normal, float3 viewDirection, inout float4 distanceMul, float refractionsDepthFactor, float fresnel, uint eyeIndex, float3 viewPosition, float noise, float depth, float a_w1VerticalDepth, float a_w1PathLength)
{
	float w1PathLength = a_w1PathLength;
#			if defined(REFRACTIONS)
	// (W1) "Refraction: Scale by Depth": the screen-space refraction offset grows with the water depth (none at the water line, full
	// from 48 units down), as CryEngine 2 scales its refraction perturbation by depth (Sousa, GDC 2008): the shore no longer smears
	// above-water objects into the refraction. Unknown depth (< 0): unchanged. Off: x 1.
	const float w1RefractionScale = ((W1Flags() & kW1RefractionFlag) && a_w1VerticalDepth >= 0.0) ? W1Body::RefractionDepthScale(a_w1VerticalDepth) : 1.0;
	float4 refractionNormal = mul(transpose(TextureProj[eyeIndex]), float4((VarAmounts.w * refractionsDepthFactor * w1RefractionScale * normal.xy) + input.MPosition.xy, input.MPosition.z, 1));

	float2 refractionUvRaw = float2(refractionNormal.x, refractionNormal.w - refractionNormal.y) / refractionNormal.ww;
#				if !defined(VR)
	// (W1, official #3377) The same switch keeps the refracted UV half a texel inside the rendered region of both the refraction and the
	// depth targets: under dynamic resolution / upscaling, reads past it hit stale texels or out-of-range loads.
	const bool w1RefractionClamp = (W1Flags() & kW1RefractionFlag) != 0;
	float2 w1RefractionMinUV = 0.0;
	float2 w1RefractionMaxUV = 1.0;
	[branch] if (w1RefractionClamp)
	{
		uint2 refractionDimensions;
		RefractionTex.GetDimensions(refractionDimensions.x, refractionDimensions.y);
		const float2 refractionRenderSize = float2(refractionDimensions) * FrameBuffer::DynamicResolutionParams1.xy;
		const float2 depthRenderSize = FrameBuffer::DynamicResolutionParams1.xy / VPOSOffset.xy;
		w1RefractionMinUV = max(0.5 / refractionRenderSize, 0.5 / depthRenderSize);
		w1RefractionMaxUV = min((floor(refractionRenderSize) - 0.5) / refractionRenderSize, (floor(depthRenderSize) - 0.5) / depthRenderSize);
		refractionUvRaw = clamp(refractionUvRaw, w1RefractionMinUV, w1RefractionMaxUV);
	}
#				endif
	refractionUvRaw = Stereo::ConvertToStereoUV(refractionUvRaw, eyeIndex);  // need to convert here for VR due to refractionNormal values

#				if defined(VR)
	float2 refractionUvRawNoStereo = Stereo::ConvertFromStereoUV(refractionUvRaw, eyeIndex, 1);
#				endif

	float2 screenPosition = FrameBuffer::DynamicResolutionParams1.xy * (FrameBuffer::DynamicResolutionParams2.xy * input.HPosition.xy);

	float2 refractionScreenPosition = FrameBuffer::DynamicResolutionParams1.xy * (refractionUvRaw / VPOSOffset.xy);
	float4 refractionWorldPosition = float4(input.WPosition.xyz * depth / viewPosition.z, 0);

#				if defined(DEPTH) && !defined(VERTEX_ALPHA_DEPTH)
	float refractionDepth = GetScreenDepthWater(refractionScreenPosition);

#					if !defined(VR)
	float refractionDepthMul = length(float3((((VPOSOffset.zw + refractionUvRaw) * 2 - 1)) * refractionDepth / ProjData.xy, refractionDepth));
#					else
	float refractionDepthMul = CalculateDepthMultFromUV(refractionUvRawNoStereo, refractionDepth, eyeIndex);
#					endif  //VR

	float3 refractionDepthAdjustedViewDirection = -viewDirection * refractionDepthMul;
	float refractionViewSurfaceAngle = dot(refractionDepthAdjustedViewDirection, ReflectPlane[eyeIndex].xyz);

	// (44b) Camera on the water plane: 0 / 0 here. The divisor keeps its sign, never below 1e-4 units.
	float refractionPlaneMul = (1 - ReflectPlane[eyeIndex].w / (refractionViewSurfaceAngle < 0.0 ? min(refractionViewSurfaceAngle, -1e-4) : max(refractionViewSurfaceAngle, 1e-4)));

	if (refractionPlaneMul < 0.0) {
		refractionUvRaw = FrameBuffer::DynamicResolutionParams2.xy * input.HPosition.xy * VPOSOffset.xy + VPOSOffset.zw;  // This value is already stereo converted for VR
	} else {
		distanceMul = saturate(refractionPlaneMul * float4(length(refractionDepthAdjustedViewDirection).xx, abs(refractionViewSurfaceAngle).xx) / FogParam.z);
		w1PathLength = refractionPlaneMul * length(refractionDepthAdjustedViewDirection);  // (W1) the refracted ray's length under the water

#					if defined(VR)
		refractionWorldPosition = mul(FrameBuffer::CameraViewProjInverse[eyeIndex], float4((refractionUvRawNoStereo * 2 - 1), DepthTex.Load(float3(refractionScreenPosition, 0)).x, 1));
#					else
		refractionWorldPosition = mul(FrameBuffer::CameraViewProjInverse[eyeIndex], float4((refractionUvRaw * 2 - 1) * float2(1, -1), DepthTex.Load(float3(refractionScreenPosition, 0)).x, 1));
#					endif
		refractionWorldPosition.xyz /= refractionWorldPosition.w;
	}
#				endif

#				if !defined(VR)
	// (W1, #3377) Clamped again: the in-front-of-water fallback above replaces refractionUvRaw.
	[flatten] if (w1RefractionClamp)
		refractionUvRaw = clamp(refractionUvRaw, w1RefractionMinUV, w1RefractionMaxUV);
#				endif
	float2 refractionUV = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(refractionUvRaw);
	float3 refractionColor = RefractionTex.Sample(RefractionSampler, refractionUV).xyz;
	float3 refractionDiffuseColor = lerp(Color::Water(ShallowColor.xyz), Color::Water(DeepColor.xyz), distanceMul.y);

#				if defined(UNDERWATER)
	float refractionMul = 0;
#				else
	float refractionMul = 1 - pow(saturate((-distanceMul.x * FogParam.z + FogParam.z) / FogParam.w), FogNearColor.w);
#				endif

	DiffuseOutput output;
	output.refractionColor = refractionColor;
	output.refractionDiffuseColor = refractionDiffuseColor;
	output.depth = depth;
	output.refractionMul = refractionMul;
	output.w1PathLength = w1PathLength;
	return output;
#			else
	DiffuseOutput output;
	output.refractionColor = lerp(Color::Water(ShallowColor.xyz), Color::Water(DeepColor.xyz), fresnel) * GetLdotN(normal);
	output.refractionDiffuseColor = output.refractionColor;
	output.depth = 1;
	output.refractionMul = 1;
	output.w1PathLength = -1.0;  // (W1) no refraction: no measured depth (LOD, simple water)
	return output;
#			endif
}

float3 GetSunColor(float3 normal, float3 viewDirection)
{
#			if defined(UNDERWATER)
	return 0.0.xxx;
#			else
	if (Permutation::PixelShaderDescriptor & Permutation::WaterFlags::Interior)
		return 0.0.xxx;

	float3 reflectionDirection = reflect(viewDirection, normal);
	// (48n, official CS #3065) pow(0, 0) through exp2(0 * -inf) is NaN.
	float reflectionMul = VarAmounts.x > 0 ? exp2(VarAmounts.x * log2(saturate(dot(reflectionDirection, SunDir.xyz)))) : 1.0;

	float llDirLightMult = (SharedData::linearLightingSettings.enableLinearLighting && !SharedData::linearLightingSettings.isDirLightLinear) ? SharedData::linearLightingSettings.dirLightMult : 1.0f;
	return reflectionMul * Color::DirectionalLight(SunColor.xyz / max(llDirLightMult, 1e-5), SharedData::linearLightingSettings.isDirLightLinear) * SunDir.w * DeepColor.w * llDirLightMult;
#			endif
}
#		endif

#		if defined(LIGHT_LIMIT_FIX)
#			include "LightLimitFix/LightLimitFix.hlsli"
#		endif

#		if defined(ISL) && defined(LIGHT_LIMIT_FIX)
#			include "InverseSquareLighting/InverseSquareLighting.hlsli"
#		endif

#		if defined(IBL)
#			include "IBL/IBL.hlsli"
#		endif

#		if defined(EXP_HEIGHT_FOG) && !defined(UNDERWATER) && (defined(SIMPLE) || defined(LOD) || defined(SPECULAR))
#			include "Common/WaterReflectionFog.hlsli"
/// (52g) Fog in Water Reflections (declared above GetWaterSpecularColor). Dynamic Cubemaps' "with sky" capture is the whole scene seen
/// from the camera, captured before the fog: per texel its stored position says what it shows. Sky (or never captured: the capture
/// shows the engine cubemap's sky / distant land there) gets the on-screen sky's fog in direction R; an object gets the fog it has on
/// screen at its distance (WaterReflectionFog::GeometryQuery), so near banks and trees are no longer fogged as if at the horizon. The
/// engine cubemap (distant LOD land, fogged when the engine drew it, and sky; no positions) gets the sky's fog where the capture shows
/// sky, nothing elsewhere ("fog as sky everywhere" while "Engine Cubemap: Fog Only Its Sky" is off).
float3 WaterReflectionFogMix(PS_INPUT input, float3 a_dynamicCubemap, float3 a_engineCubemap, float a_engineWeight, float3 a_R, uint eyeIndex)
{
	// The game's fog for when ISSAOComposite's constants are not there yet (first frames): the water's own, as 52f.
	float3 fallbackColor = Color::Fog(input.FogParam.xyz);
#			if defined(IBL)
	if (SharedData::iblSettings.EnableDiffuseIBL && !SharedData::InInterior)
		fallbackColor = ImageBasedLighting::GetFogIBLColor(fallbackColor);
#			endif
	const float fallbackAmount = Color::FogAlpha(input.FogParam.w);
	const float fallbackFade = PosAdjust[eyeIndex].w;

	float distance;
	const bool geometry = WaterReflectionFog::CapturedGeometry(a_R, CubeMapSampler, distance);
	// The capture's texel (sky or geometry) and, only when "Engine Cubemap: Fog Only Its Sky" is off over a geometry texel, the sky for the
	// engine cubemap: one fog evaluation in a loop (the fog chain once in the shader: compile time).
	const bool engineNeedsSky = geometry && !(WaterReflectionFog::Flags() & WaterReflectionFog::kFlagEngineSkyOnly) && a_engineWeight > 0.0;
	float4 captureFog = 0.0;
	float4 engineFog = 0.0;
	[loop] for (uint fogPass = 0; fogPass < (engineNeedsSky ? 2u : 1u); ++fogPass)
	{
		WaterReflectionFog::Query query = WaterReflectionFog::SkyQuery(a_R, eyeIndex);
		[flatten] if (fogPass == 0 && geometry)
			query = WaterReflectionFog::GeometryQuery(a_R, distance, eyeIndex);
		const float4 fog = WaterReflectionFog::Evaluate(query, eyeIndex, input.HPosition.xy, fallbackColor, fallbackAmount, fallbackFade);
		if (fogPass == 0)
			captureFog = fog;
		else
			engineFog = fog;
	}
	if (!geometry)
		engineFog = captureFog;  // sky: the same fog for both cubemaps
	const float3 dynamicCubemap = lerp(a_dynamicCubemap, captureFog.rgb, captureFog.a);
	const float3 engineCubemap = lerp(a_engineCubemap, engineFog.rgb, engineFog.a);
	return lerp(dynamicCubemap, engineCubemap, a_engineWeight);
}
#		endif

#		if defined(RT_POINT_SHADOWS) && defined(LIGHT_LIMIT_FIX)
#			include "RayTracing/PointLightShadows.hlsli"
#			include "RayTracing/WaterOwnLights.hlsli"  // (R8) New Rules: Water This Frame
#		endif
// (47o) "Skip SSPLS on Water" (47k) is permanent: water draws no screen-space point-light shadows (SSPLS.hlsli is not included).
#		if (defined(SIMPLE) || defined(LOD) || defined(SPECULAR)) && !defined(UNDERWATER)
// (W1) The water body (after the IBL include: the shared light split uses ImageBasedLighting).
#			include "Common/SceneLightSplit.hlsli"

/// (W1) What the water body switches add to one water pixel (see W1WaterBody).
struct W1BodyResult
{
	float3 transmittance;  // per-channel transmittance of the water column ("Colour by Depth"; 0 = opaque / no refraction)
	float foamAlpha;       // foam coverage ("Shore Foam", "Rapids White Water")
	float3 foamColor;      // lit foam colour
};

#				if defined(FLOWMAP)
/// (W1) Foam noise on flowing water: evaluated at the four flow-advected UVs GetWaterNormal reads the flow normals at, blended with the
/// same weights, so the foam drifts with the flow (Vlachos 2010). a_speed / a_mask: the flowmap's speed (alpha) and blend mask (blue).
float W1FlowFoamNoise(PS_INPUT input, out float a_speed, out float a_mask)
{
	const float2 normalMul = 0.5 + -(-0.5 + abs(frac(input.TexCoord2.zw * (64 * input.TexCoord4)) * 2 - 1));
	const float uvShift = 1 / (128 * input.TexCoord4);
	float4 c0, c1, c2, c3;
	const float2 uv0 = W1FlowmapPhaseUV(input, uvShift.xx, 9.92, 0, c0);
	const float2 uv1 = W1FlowmapPhaseUV(input, float2(0, uvShift), 10.64, 0.27, c1);
	const float2 uv2 = W1FlowmapPhaseUV(input, 0.0.xx, 8, 0, c2);
	const float2 uv3 = W1FlowmapPhaseUV(input, float2(uvShift, 0), 8.48, 0.62, c3);
	const float4 weights = float4((1 - normalMul.y) * (1 - normalMul.x), (1 - normalMul.y) * normalMul.x, normalMul.y * normalMul.x, normalMul.y * (1 - normalMul.x));
	const float4 color = weights.x * c0 + weights.y * c1 + weights.z * c2 + weights.w * c3;
	a_speed = color.w;
	a_mask = color.z;
	// The flow UV repeats the flowmap normal texture once per unit; foam cells at 3 per unit.
	const float4 noise = float4(W1Body::FoamNoise(uv0 * 3.0), W1Body::FoamNoise(uv1 * 3.0), W1Body::FoamNoise(uv2 * 3.0), W1Body::FoamNoise(uv3 * 3.0));
	return dot(noise, weights);
}
#				endif

/// (W1) Water body: the sun shadow / sky occlusion of the water's own colour, per-channel absorption, foam. Called only while one of
/// those switches is on. Updates the colour GetWaterDiffuseColor returned (refractionDiffuseColor = the water's scatter colour).
/// Lighting-term ownership: the water body's direct-sun occlusion = ShadowSampling::GetWaterShadow (the water's existing sun-shadow
/// owner, the same call the sun highlight uses; nobody shadowed the body before); its sky occlusion = the Skylighting probes (owner of
/// diffuse sky occlusion; nobody occluded the body before).
void W1WaterBody(PS_INPUT input, float3 viewDirection, uint eyeIndex, float screenNoise, uint flags, float verticalDepth, inout DiffuseOutput d, out W1BodyResult r)
{
	r.transmittance = 0.0;
	r.foamAlpha = 0.0;
	r.foamColor = 0.0;

	const bool interior = (Permutation::PixelShaderDescriptor & Permutation::WaterFlags::Interior) || SharedData::InInterior;
	// The sun and ambient light the engine lit the water colours with (SceneLightSplit: the one split Effect also uses).
	const float3 dirLight = SceneLightSplit::DirectionalColor();
	const float3 ambientLight = SceneLightSplit::AmbientColor();

	// Sun visibility through the water column (the midpoint of its first 128 units along the refracted ray) and sky visibility at the
	// surface: for the body's own colour and for the foam.
	float sunVisibility = 1.0;
	float skyVisibility = 1.0;
	[branch] if (!interior && (flags & (kW1BodyShadowFlag | kW1ShoreFoamFlag | kW1RapidsFlag)))
	{
		float3 refracted = refract(viewDirection, float3(0, 0, 1), 1.0 / 1.333);
		refracted = dot(refracted, refracted) > 0.0 ? refracted : viewDirection;
		const float column = d.w1PathLength > 0.0 ? min(d.w1PathLength, 128.0) : 0.0;
		const float3 samplePosition = input.WPosition.xyz + refracted * (0.5 * column);
		sunVisibility = ShadowSampling::GetWaterShadow(screenNoise, samplePosition, eyeIndex);
#				if defined(EXP_HEIGHT_FOG)
		sunVisibility *= WeatherFog::SunlightAttenuation(input.WPosition.z);  // as the sun highlight (1 unless "CS Fog Takes Over" applies)
#				endif
#				if defined(SKYLIGHTING)
		// Lighting's diffuse sky occlusion (SKYLIGHTING_DIFFUSE_VISIBILITY, the one definition), for an up-facing surface.
#					if defined(VR)
		const float3 positionMSSkylight = input.WPosition.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz - FrameBuffer::CameraPosAdjust[0].xyz;
#					else
		const float3 positionMSSkylight = input.WPosition.xyz;
#					endif
		sh2 skylightingSH = Skylighting::sample(SharedData::skylightingSettings, Skylighting::SkylightingProbeArray, Skylighting::stbn_vec3_2Dx1D_128x128x64, input.HPosition.xy, positionMSSkylight, float3(0, 0, 1));
		SKYLIGHTING_DIFFUSE_VISIBILITY(skyVisibility, SharedData::skylightingSettings, skylightingSH, float3(0, 0, 1), Skylighting::getFadeOutFactorRaw(input.WPosition.xyz));
#				endif
	}

#				if !defined(REFRACTIONS)
	// "Colour by Depth" without depth (LOD / simple water): infinitely deep water, i.e. the Deep colour, as near deep water shows it
	// (the game used lerp(Shallow, Deep, Fresnel) x sun angle here: a different colour than the near water next to it).
	[flatten] if (flags & kW1AbsorptionFlag)
	{
		d.refractionDiffuseColor = Color::Water(DeepColor.xyz);
		d.refractionColor = d.refractionDiffuseColor;
	}
#				endif

	[branch] if (flags & kW1BodyShadowFlag)
	{
		// Official #1874's split (SceneLightSplit::DirectionalPart): the sun part takes the sun visibility, the rest the sky visibility
		// (both 1 indoors).
		const float3 dirPart = SceneLightSplit::DirectionalPart(d.refractionDiffuseColor, ambientLight, dirLight);
		d.refractionDiffuseColor = dirPart * sunVisibility + (d.refractionDiffuseColor - dirPart) * skyVisibility;
#				if !defined(REFRACTIONS)
		d.refractionColor = d.refractionDiffuseColor;
#				endif
	}

#				if defined(REFRACTIONS)
	[branch] if (flags & kW1AbsorptionFlag)
	{
		const float3 relativeAbsorption = W1Body::RelativeAbsorption(Color::Water(ShallowColor.xyz), dirLight + ambientLight);
		const float meanFreePath = W1Body::MeanFreePath(FogParam.z, FogParam.w, FogNearColor.w);
		r.transmittance = W1Body::Transmittance(d.w1PathLength, meanFreePath, relativeAbsorption, 1.0 - d.refractionMul);
	}
#				endif

	// Foam: a thin band where the water is shallow (shore, rocks, legs), broken up by generated foam cells; on fast flow it gives way to
	// the rapids' own foam meshes (Natural Waterfalls), and "Rapids White Water" (off by default for that reason) covers fast flow.
	float foamAmount = 0.0;
	float flowSpeed = 0.0;
	float flowMask = 0.0;
#				if defined(FLOWMAP)
	{
		const float4 flowColor = FlowMapTex.SampleLevel(FlowMapSampler, input.TexCoord2.zw, 0);
		flowSpeed = flowColor.w;
		flowMask = flowColor.z;
	}
#				endif
#				if defined(DEPTH) && !defined(VERTEX_ALPHA_DEPTH)
	[flatten] if ((flags & kW1ShoreFoamFlag) && verticalDepth >= 0.0)
		foamAmount = (1.0 - smoothstep(0.0, W1Body::kShoreFoamWidth, verticalDepth)) * (1.0 - smoothstep(W1Body::kFastFlowStart, W1Body::kFastFlowEnd, flowSpeed));
#				endif
#				if defined(FLOWMAP)
	[flatten] if (flags & kW1RapidsFlag)
		foamAmount = max(foamAmount, smoothstep(W1Body::kRapidsStart, W1Body::kRapidsEnd, flowSpeed) * saturate(flowMask * 2.0) * 0.8);
#				endif
	foamAmount *= W1Body::FoamDistanceFade(input.WPosition.w);
	[branch] if (foamAmount > 1e-3)
	{
#				if defined(FLOWMAP)
		float noiseSpeed, noiseMask;
		const float noise = W1FlowFoamNoise(input, noiseSpeed, noiseMask);
#				else
		const float2 worldXY = input.WPosition.xy + FrameBuffer::CameraPosAdjust[eyeIndex].xy;
		const float noise = W1Body::FoamNoise(worldXY / W1Body::kFoamScale + float2(0.11, 0.07) * SharedData::Timer);
#				endif
		r.foamAlpha = W1Body::FoamCoverage(noise, foamAmount);
		const float sunTerm = interior ? 0.0 : saturate(SharedData::DirLightDirection.z) * sunVisibility;
		r.foamColor = W1Body::kFoamAlbedo * (dirLight * sunTerm + ambientLight * skyVisibility);
	}
}
#		endif


PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;

	uint eyeIndex = Stereo::GetEyeIndexPS(input.HPosition, VPOSOffset);
	float2 screenPosition = FrameBuffer::DynamicResolutionParams1.xy * (FrameBuffer::DynamicResolutionParams2.xy * input.HPosition.xy);

#		if defined(SIMPLE) || defined(UNDERWATER) || defined(LOD) || defined(SPECULAR)
	float3 viewDirection = normalize(input.WPosition.xyz);

	float distanceFactor = saturate(lerp(FrameBuffer::FrameParams.w, 1, (input.WPosition.w - 8192) / (WaterParams.x - 8192)));
	float4 distanceMul = saturate(lerp(VarAmounts.z, 1, -(distanceFactor - 1))).xxxx;

	bool isSpecular = false;

	float depth = 0;
	// (W1) Measured water depth under this pixel and the under-water length of the (unrefracted) view ray, unsaturated game units;
	// < 0 = the permutation measures no depth (vertex-alpha depth, LOD, simple). Only the W1 paths read them.
	float w1VerticalDepth = -1.0;
	float w1PathLength = -1.0;

#			if defined(DEPTH)
#				if defined(VERTEX_ALPHA_DEPTH)
#					if defined(VC)
	distanceMul = saturate(input.TexCoord3.z);
#					endif
#				else
	distanceMul = 0;

	depth = GetScreenDepthWater(screenPosition);
	float2 depthOffset =
		FrameBuffer::DynamicResolutionParams2.xy * input.HPosition.xy * VPOSOffset.xy + VPOSOffset.zw;
#					if !defined(VR)
	float depthMul = length(float3((depthOffset * 2 - 1) * depth / ProjData.xy, depth));
#					else
	float depthMul = CalculateDepthMultFromUV(Stereo::ConvertFromStereoUV(depthOffset, eyeIndex, 1), depth, eyeIndex);
#					endif  //VR
	float3 depthAdjustedViewDirection = -viewDirection * depthMul;
	float viewSurfaceAngle = dot(depthAdjustedViewDirection, ReflectPlane[eyeIndex].xyz);

	// (44b) Camera on the water plane: 0 / 0 here. The divisor keeps its sign, never below 1e-4 units.
	float planeMul = (1 - ReflectPlane[eyeIndex].w / (viewSurfaceAngle < 0.0 ? min(viewSurfaceAngle, -1e-4) : max(viewSurfaceAngle, 1e-4)));
	distanceMul = saturate(
		planeMul * float4(length(depthAdjustedViewDirection).xx, abs(viewSurfaceAngle).xx) /
		FogParam.z);
	w1VerticalDepth = max(planeMul * abs(viewSurfaceAngle), 0.0);
	w1PathLength = max(planeMul * length(depthAdjustedViewDirection), 0.0);
#				endif
#			endif

#			if defined(UNDERWATER)
	float4 depthControl = float4(0, 1, 1, 0);
#			elif defined(LOD)
	float4 depthControl = float4(1, 0, 0, 1);
#			elif defined(SPECULAR) && (NUM_SPECULAR_LIGHTS != 0)
	float4 depthControl = float4(0, 0, 1, 0);
#			else
	float4 depthControl = DepthControl * (distanceMul - 1) + 1;
#			endif
	float3 viewPosition = mul(FrameBuffer::CameraView[eyeIndex], float4(input.WPosition.xyz, 1)).xyz;
	float2 screenUV = FrameBuffer::ViewToUV(viewPosition, true, eyeIndex);

	WaterNormalData waterData = GetWaterNormal(input, distanceFactor, depthControl.z, viewDirection, depth, eyeIndex);
	float3 normal = waterData.normal;

	float fresnel = GetFresnelValue(normal, viewDirection);

#			if defined(SPECULAR) && (NUM_SPECULAR_LIGHTS != 0)
	float3 finalColor = 0.0.xxx;

	// (47i) "Skip Engine Water Point-Light Highlights" (Light Limit Fix; (47m) permanent, (47o) shader side): with Light Limit Fix these
	// engine passes add nothing (Hooks.cpp skips them); the clustered water loop lights the water with every light (with ray-traced
	// shadows where available).
#				if !defined(LIGHT_LIMIT_FIX)
	for (int lightIndex = 0; lightIndex < NUM_SPECULAR_LIGHTS; ++lightIndex) {
		float3 lightVector = LightPos[lightIndex].xyz - (PosAdjust[eyeIndex].xyz + input.WPosition.xyz);
		float3 lightDirection = normalize(normalize(lightVector) - viewDirection);
		float lightFade = saturate(length(lightVector) / LightPos[lightIndex].w);
		float lightColorMul = (1 - lightFade * lightFade);
		float LdotN = saturate(dot(lightDirection, normal));
		float3 lightColor = (Color::PointLight(LightColor[lightIndex].xyz) * pow(LdotN, FresnelRI.z)) * lightColorMul;
		finalColor += lightColor;
	}
#				endif

	finalColor *= fresnel;
#				if defined(WETNESS_EFFECTS) && defined(DEBUG_WETNESS_EFFECTS)
	// DEBUG MODE: Override specular color with debug visualization
	float3 debugColor = WetnessEffects::GetDebugWetnessColorSpecular(waterData.rippleInfo, 2.5, 4.0);
	if (any(debugColor)) {
		finalColor = debugColor;
	}
#				endif

	isSpecular = true;
#			else

	float shadow = 1;

	float screenNoise = Random::InterleavedGradientNoise(input.HPosition.xy, SharedData::FrameCount);

	float3 specularColor = GetWaterSpecularColor(input, normal, viewDirection, distanceFactor, depthControl.y, eyeIndex);
	DiffuseOutput diffuseOutput = GetWaterDiffuseColor(input, normal, viewDirection, distanceMul, depthControl.y, fresnel, eyeIndex, viewPosition, screenNoise, depth, w1VerticalDepth, w1PathLength);

#				if !defined(UNDERWATER)
	// (W1) Water body switches (all off: nothing below runs and the colour is 54o's).
	const uint w1Flags = W1Flags();
	W1BodyResult w1Body;
	w1Body.transmittance = 0.0;
	w1Body.foamAlpha = 0.0;
	w1Body.foamColor = 0.0;
	[branch] if (w1Flags & (kW1BodyShadowFlag | kW1AbsorptionFlag | kW1ShoreFoamFlag | kW1RapidsFlag))
		W1WaterBody(input, viewDirection, eyeIndex, screenNoise, w1Flags, w1VerticalDepth, diffuseOutput, w1Body);
#				endif

	float3 diffuseColor = lerp(diffuseOutput.refractionColor, diffuseOutput.refractionDiffuseColor, diffuseOutput.refractionMul);
#				if !defined(UNDERWATER)
	// (W1) Colour by Depth: what the refraction keeps per channel, the rest is the water's (shadowed) scatter colour.
	[flatten] if (w1Flags & kW1AbsorptionFlag)
		diffuseColor = lerp(diffuseOutput.refractionDiffuseColor, diffuseOutput.refractionColor, w1Body.transmittance);
#				endif

	depthControl = DepthControl * (distanceMul - 1) + 1;

	float3 specularLighting = 0;

#				if defined(LIGHT_LIMIT_FIX)
	uint lightCount = 0;

	uint clusterIndex = 0;
	if (LightLimitFix::GetClusterIndex(screenUV, viewPosition.z, clusterIndex)) {
		lightCount = LightLimitFix::lightGrid[clusterIndex].lightCount;
		uint lightOffset = LightLimitFix::lightGrid[clusterIndex].offset;
		[loop] for (uint i = 0; i < lightCount; i++)
		{
			uint clusteredLightIndex = LightLimitFix::lightList[lightOffset + i];
			LightLimitFix::Light light = LightLimitFix::lights[clusteredLightIndex];
			// (47i) Skip Engine Water Point-Light Highlights ((47o) shader side permanent): the engine's shadow-casting lights too.
			if (LightLimitFix::IsLightIgnored(light)) {
				continue;
			}

			float3 lightDirection = light.positionWS[eyeIndex].xyz - input.WPosition.xyz;
			float lightDist = length(lightDirection);

#					if defined(ISL)
			float intensityMultiplier = InverseSquareLighting::GetAttenuation(lightDist, light);
#					else
			float intensityFactor = saturate(lightDist / light.radius);
			float intensityMultiplier = 1 - intensityFactor * intensityFactor;
#					endif

			float3 normalizedLightDirection = normalize(lightDirection);

			float3 H = normalize(normalizedLightDirection - viewDirection);
			float HdotN = saturate(dot(H, normal));

			const bool isPointLightLinear = light.lightFlags & LightLimitFix::LightFlags::Linear;
			float3 lightColor = Color::PointLight(light.color.xyz, isPointLightLinear) * pow(HdotN, FresnelRI.z) * light.fade;

#					if defined(RT_POINT_SHADOWS)
			// (46b) Ray-traced visibility: only where this fragment is the traced surface (water itself is drawn
			// after the depth prepass, so in practice its point lights keep the old path below).
			float rtVisibility = 1.0;
			bool rtShadow = false;
			[branch] if (!FrameBuffer::FrameParams.z)
			{
				rtShadow = RTPointShadows::Get(light.rtShadow, input.HPosition.xy, screenUV, viewPosition.z, eyeIndex, rtVisibility);
				// (47h) Point Light Shadows on Water: else the traced visibility of the shallow bed under this water (GetWater).
				[branch] if (!rtShadow)
				{
					// (R8) New Rules: Water This Frame: this frame's water surface and the water's own lights (t120 / t121); unbound: the 47i path.
					bool ownActive;
					rtShadow = RTWaterOwn::Get(light.rtShadow, input.HPosition.xy, screenUV, viewPosition.xyz, rtVisibility, ownActive);
					[branch] if (!ownActive)
						rtShadow = RTPointShadows::GetWater(light.rtShadow, input.HPosition.xy, screenUV, viewPosition.xyz, lightDist, eyeIndex, rtVisibility);
				}
			}
			if (rtShadow)
				lightColor *= rtVisibility;
#					else
			const bool rtShadow = false;
			const float rtVisibility = 1.0;
#					endif


			specularLighting += lightColor * intensityMultiplier;
		}
	}
	specularColor += specularLighting * 3;
#				endif

#				if defined(UNDERWATER)
	float3 finalSpecularColor = lerp(Color::Water(ShallowColor.xyz), specularColor, 0.5);
	float3 finalColor = saturate(1 - input.WPosition.w * 0.002) * ((1 - fresnel) * (diffuseColor - finalSpecularColor)) + finalSpecularColor;
	// Add ripple and splash color effects for underwater
#					if defined(WETNESS_EFFECTS) && defined(DEBUG_WETNESS_EFFECTS)
	// DEBUG MODE: Override water color with debug visualization (darker for underwater)
	float3 debugColor = WetnessEffects::GetDebugWetnessColorUnderwater(waterData.rippleInfo, 1.5, 2.0);
	if (any(debugColor)) {
		finalColor = debugColor;
	}
#					endif
#				else
	float3 sunColor = GetSunColor(normal, viewDirection);

	if (!(Permutation::PixelShaderDescriptor & Permutation::WaterFlags::Interior) && any(sunColor > 0.0)) {
		sunColor *= ShadowSampling::GetWaterShadow(screenNoise, input.WPosition.xyz, eyeIndex);
#					if defined(EXP_HEIGHT_FOG)
		sunColor *= WeatherFog::SunlightAttenuation(input.WPosition.z);  // (47d) 1 unless "CS Fog Takes Over" applies
#					endif
#					if defined(COMMON_PHYS_SKY_HLSLI)
		// (49h) "Sun Highlight on Water Follows the Atmosphere" (PhysicalSky::NightFlags bit 8): x the transmittance toward the light,
		// as Lighting / Effect / grass get it. Off: 49g.
		[branch] if (SharedData::physSkyData.enabled && (SharedData::physSkyNightData.Flags & kWaterSunTransmittanceFlag))
			sunColor *= PhysSky::SampleTr(normalize(SharedData::DirLightDirection.xyz), SampColorSampler);
#					endif
	}

#					if defined(VC)
	float specularFraction = lerp(1, fresnel * diffuseOutput.refractionMul, distanceFactor);
	float3 finalColorPreFog = lerp(diffuseColor, specularColor, specularFraction) + sunColor * depthControl.w;
	// (W1) Foam covers the water (body, reflection and sun highlight) before the fog.
	[flatten] if (w1Flags & (kW1ShoreFoamFlag | kW1RapidsFlag))
		finalColorPreFog = lerp(finalColorPreFog, w1Body.foamColor, w1Body.foamAlpha);
	float3 fogColor = Color::Fog(input.FogParam.xyz);
	float fogFactor = Color::FogAlpha(input.FogParam.w);
	float weatherFogAmount = 0.0;  // (47b)
#						if defined(IBL)
	if (SharedData::iblSettings.EnableDiffuseIBL && !SharedData::InInterior) {
		fogColor = ImageBasedLighting::GetFogIBLColor(fogColor);
	}
#						endif
#						if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled)
	{
		// (batch 38, A1) + volumetric fog when drawn by the main camera
		// (47b) the game's own fog (weather / room, with the water's fog fade) under the height fog; no-op while off
		// (47d) or, with "CS Fog Takes Over", the weather's fog as a layer of the height fog
		const bool useVolumetricFog = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld) != 0;
		float4 exponentialHeightFog = ExponentialHeightFog::GetFog(input.WPosition.xyz, FrameBuffer::CameraPosAdjust[eyeIndex].xyz, fogColor, fogFactor, PosAdjust[eyeIndex].w, useVolumetricFog, eyeIndex, input.HPosition.xy, weatherFogAmount);
		fogColor = exponentialHeightFog.xyz;
		fogFactor = exponentialHeightFog.w;
	}
	else
#						endif
	fogColor *= PosAdjust[eyeIndex].w;

	float3 finalColor = lerp(finalColorPreFog, fogColor, fogFactor);
#						if defined(PHYSICAL_SKY)
	finalColor = ApplyWaterAerialPerspective(finalColor, input.WPosition.xyz, input.HPosition.xy, weatherFogAmount);  // (47b) Sky Fixes
#						endif
#						if defined(WETNESS_EFFECTS) && defined(DEBUG_WETNESS_EFFECTS)
	// DEBUG MODE: Override water color with debug visualization
	float3 debugColor = WetnessEffects::GetDebugWetnessColorStandard(waterData.rippleInfo, 2.0, 3.0);
	if (any(debugColor)) {
		finalColor = debugColor;
	}
#						endif

#					else
	float specularFraction = lerp(1, fresnel, distanceFactor);
	float3 finalColorPreFog = lerp(diffuseOutput.refractionDiffuseColor, specularColor, specularFraction) + sunColor * depthControl.w;
	// (W1) Colour by Depth / foam. The game composes final = lerp(refraction, surface, m) (m = refractionMul, its opacity curve;
	// surface = lerp(scatter, reflection, F') + sun, fogged). With Colour by Depth the reflection keeps the game's weight W = m x F'
	// (reflections and the RT water layer look as before), and the rest (1 - W) is the water body, per channel:
	//   T x refraction + (1 - T) x scatter;
	// foam (alpha a) covers all of it. As one surface term for the unchanged fog chain below (the fog and the aerial perspective are
	// affine, so fog(N / q) x q = the fog of each part with its own weight): refraction weight wR = (1 - a)(1 - W) T (per channel),
	// surface weight q = 1 - wR, surface colour N / q with N = (1 - a)[(1 - W)(1 - T) scatter + W reflection + m sun] + a foam.
	// Foam without Colour by Depth: the game's own composition with wR = (1 - a)(1 - m), N = (1 - a) m surface + a foam.
	float3 w1RefractionWeight = 0.0;
	float3 w1SurfaceWeight = 1.0;
	[branch] if (w1Flags & (kW1AbsorptionFlag | kW1ShoreFoamFlag | kW1RapidsFlag))
	{
		const float w1Opacity = diffuseOutput.refractionMul;
		float3 refractionWeight;
		float3 surfaceNumerator;
		[flatten] if (w1Flags & kW1AbsorptionFlag)
		{
			const float reflectionWeight = w1Opacity * specularFraction;
			refractionWeight = (1.0 - reflectionWeight) * w1Body.transmittance;
			surfaceNumerator = (1.0 - reflectionWeight) * (1.0 - w1Body.transmittance) * diffuseOutput.refractionDiffuseColor +
			                   reflectionWeight * specularColor + w1Opacity * sunColor * depthControl.w;
		}
		else
		{
			refractionWeight = 1.0 - w1Opacity;
			surfaceNumerator = w1Opacity * finalColorPreFog;
		}
		w1RefractionWeight = (1.0 - w1Body.foamAlpha) * refractionWeight;
		w1SurfaceWeight = 1.0 - w1RefractionWeight;
		finalColorPreFog = ((1.0 - w1Body.foamAlpha) * surfaceNumerator + w1Body.foamAlpha * w1Body.foamColor) / max(w1SurfaceWeight, 1e-4);
	}
	float3 preFogColor = Color::Fog(input.FogParam.xyz);
	float preFogFactor = Color::FogAlpha(input.FogParam.w);
	float weatherFogAmount = 0.0;  // (47b)
#						if defined(IBL)
	if (SharedData::iblSettings.EnableDiffuseIBL && !SharedData::InInterior) {
		preFogColor = ImageBasedLighting::GetFogIBLColor(preFogColor);
	}
#						endif
#						if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled)
	{
		// (batch 38, A1) + volumetric fog when drawn by the main camera
		// (47b) the game's own fog (weather / room, with the water's fog fade) under the height fog; no-op while off
		// (47d) or, with "CS Fog Takes Over", the weather's fog as a layer of the height fog
		const bool useVolumetricFog = (Permutation::ExtraShaderDescriptor & Permutation::ExtraFlags::InWorld) != 0;
		float4 exponentialHeightFog = ExponentialHeightFog::GetFog(input.WPosition.xyz, FrameBuffer::CameraPosAdjust[eyeIndex].xyz, preFogColor, preFogFactor, PosAdjust[eyeIndex].w, useVolumetricFog, eyeIndex, input.HPosition.xy, weatherFogAmount);
		preFogColor = exponentialHeightFog.xyz;
		preFogFactor = exponentialHeightFog.w;
	}
	else
#						endif
	preFogColor *= PosAdjust[eyeIndex].w;

	finalColorPreFog = lerp(finalColorPreFog, preFogColor, preFogFactor);
#						if defined(PHYSICAL_SKY)
	// (47b) Sky Fixes: the surface's haze, on what the fog covers (the refraction behind is the composited scene,
	// which has its own).
	finalColorPreFog = ApplyWaterAerialPerspective(finalColorPreFog, input.WPosition.xyz, input.HPosition.xy, weatherFogAmount);
#						endif

	float3 refractionColor = diffuseOutput.refractionColor;

	float fogFactor = min(FogParam.w, pow(saturate(-diffuseOutput.depth * FogParam.y - FogParam.x), FogParam.z));
	float3 fogColor = Color::Fog(lerp(FogNearColor.xyz, FogFarColor.xyz, fogFactor));
#						if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled) {
		fogFactor = 0;
	}
#						endif
#						if defined(IBL)
	if (SharedData::iblSettings.EnableDiffuseIBL && !SharedData::InInterior) {
		fogColor = ImageBasedLighting::GetFogIBLColor(fogColor);
	}
#						endif
	refractionColor = lerp(refractionColor, fogColor, Color::FogAlpha(fogFactor));

	float3 finalColor = lerp(refractionColor, finalColorPreFog, diffuseOutput.refractionMul);
	[flatten] if (w1Flags & (kW1AbsorptionFlag | kW1ShoreFoamFlag | kW1RapidsFlag))
		finalColor = w1RefractionWeight * refractionColor + w1SurfaceWeight * finalColorPreFog;  // (W1) see above
#						if defined(WETNESS_EFFECTS) && defined(DEBUG_WETNESS_EFFECTS)
	// DEBUG MODE: Override water color with debug visualization
	float3 debugColor = WetnessEffects::GetDebugWetnessColorStandard(waterData.rippleInfo, 2.0, 3.0);
	if (any(debugColor)) {
		finalColor = debugColor;
	}
#						endif
#					endif

#				endif
#			endif
#			if !defined(UNDERWATER) && !(defined(SPECULAR) && (NUM_SPECULAR_LIGHTS != 0))
	// (52f) Debug view "Water Reflection Source" (main water passes; not the additive light passes, not underwater).
	[branch] if (WaterReflFlags() & kWaterReflDebugFlag)
		finalColor = WaterCapture::OwnerView() ? gWaterReflDebugColor * ReflectionOwner::Brightness(fresnel) : gWaterReflDebugColor;  // (53p) owner: x the Fresnel
#			endif
	// (44b) Never hand a NaN / Inf on: the water is drawn into the fp16 scene (no clamp since
	// upstream 2d3c1af68) and, with HDR on, the image-space chain after it is fp16 too.
	finalColor = ((asuint(finalColor) & 0x7F800000u) == 0x7F800000u) ? 0.0 : finalColor;
	psout.Lighting = float4(finalColor, isSpecular);
#		endif

#		if defined(STENCIL)
	float3 viewDirection = normalize(input.WorldPosition.xyz);
	// (44b) Edge-on (camera on the water plane) the two derivatives are parallel: the cross product
	// is 0 and normalize() gave NaN in the water mask. VdotN is 0 there (the mask's "no water").
	const float3 waterFaceCross = cross(ddx_coarse(input.WorldPosition.xyz), ddy_coarse(input.WorldPosition.xyz));
	const float waterFaceLen2 = dot(waterFaceCross, waterFaceCross);
	float3 normal = waterFaceLen2 > 1e-30 ? waterFaceCross * rsqrt(waterFaceLen2) : 0.0;
	float VdotN = dot(viewDirection, normal);
	psout.WaterMask = float4(0, 0, VdotN, 0);

	psout.MotionVector = MotionBlur::GetSSMotionVector(input.WorldPosition, input.PreviousWorldPosition);
#		endif

	return psout;
}

#	endif

#endif