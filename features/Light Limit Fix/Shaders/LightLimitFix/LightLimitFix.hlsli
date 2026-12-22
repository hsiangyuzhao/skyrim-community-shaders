
namespace LightLimitFix
{

#include "LightLimitFix/Common.hlsli"

	cbuffer StrictLightData : register(b3)
	{
		uint NumStrictLights;
		int RoomIndex;
		uint ShadowBitMask;
		uint StrictFlags;  // (47h) was pad0 (LightLimitFix::StrictLightDataCB::Flags)
		Light StrictLights[15];
		// (A1 items 1 / 4) Ray Tracing's sun area this frame (RayTracing::SunOwnerArea), for the occlusion owner rules in Lighting and grass:
		float4 A1SunOwnerRect;  // camera-relative xy min / max of the traced area (CombineCB Rect)
		float4 A1SunOwnerBand;  // x hand-off band width (CombineCB Band.x), y post-load fade-in (Extra.x; 0 = Ray Tracing did not write the sun mask), zw 0
	};

	/// (A1) Ray Tracing's sun area weight at a camera-relative world position: 1 inside the traced area, faded over the hand-off band and the
	/// post-load fade-in exactly as CombineCS weights its mask. Callers test A1SunOwnerBand.y > 0 first (0 = Ray Tracing did not write this
	/// frame's sun mask). The one definition for every receiver: Lighting and grass (RunGrass).
	float A1SunOwnedArea(float2 a_positionWS)
	{
		const float edge = min(min(a_positionWS.x - A1SunOwnerRect.x, A1SunOwnerRect.z - a_positionWS.x), min(a_positionWS.y - A1SunOwnerRect.y, A1SunOwnerRect.w - a_positionWS.y));
		return saturate(edge / max(A1SunOwnerBand.x, 1.0)) * saturate(A1SunOwnerBand.y);
	}

	// (U1-3) Where the sun trace had NO ANSWER and no valid neighbour on its surface filled it, CombineCS fell back to the engine's own mask:
	// its "fallen back" plane (RayTracing::sunFallback, R8: 1 there, 0 elsewhere; Ray Tracing binds it at t66 whenever it writes this frame's
	// sun mask, A1SunOwnerBand.y > 0). A filled pixel holds a ray-traced answer. (t60 is Terrain Shadows'.) Read by fragments that take the screen mask of their own
	// surface (deferred), inside the area (callers test the area first). (contract S3) .yzw: the parts of the mask CombineCS wrote there,
	// lerp(y, min(y, z), w) -- the engine's own mask, the traced visibility, its weight (0 where it fell back) --, for a forward garment layer that
	// borrows it (RayTracing/PointLightShadows.hlsli SunWithoutOwnLayer).
#if defined(RT_OWN_LAYER)
	Texture2D<unorm float4> A1SunFallback : register(t66);
#else
	Texture2D<unorm float> A1SunFallback : register(t66);
#endif

	/// (U1-3) 1 where the frame's sun mask at this pixel is a ray-traced answer (traced, or filled from its surface), 0 where it fell back.
	float A1SunAnswered(uint2 a_pixel)
	{
		return 1.0 - A1SunFallback.Load(int3(a_pixel, 0)).x;
	}

	// (47h) Ray Tracing wrote this frame's sun shadow mask and "Sun Shadow: Depth Check for Translucent Surfaces" is on.
	static const uint kStrictFlagSunDepthCheck = 1u;
	// (47i) "Skip Engine Water Point-Light Highlights": the engine's NUM_SPECULAR_LIGHTS water passes add nothing, and the clustered
	// water loop also takes the engine's shadow-casting lights (Water.hlsl). (47o) Permanent in Water.hlsl: the bit (still set by the
	// C++) is no longer read.
	static const uint kStrictFlagSkipWaterSpecular = 2u;
	// (D3, reserved in A1's Lighting batch; specs\spec-d3-reflections.md section 9) StrictFlags bits 17 - 19, nothing sets or reads them yet:
	// 17 kStrictFlagAmbientComposite (D3-6 ambient added once by the composite), 18 kStrictFlagSkyDirectional (D3-7 sky light direction),
	// 19 kStrictFlagGgxFit (D3-9 #3178 GGX energy fit); bit 20 kept free for D3. (D3-8 #3158 uses SkylightingSettings.pad0.x bit 0.)
	static const uint kStrictFlagAmbientComposite = 1u << 17;
	static const uint kStrictFlagSkyDirectional = 1u << 18;
	static const uint kStrictFlagGgxFit = 1u << 19;

	StructuredBuffer<Light> lights : register(t35);
	StructuredBuffer<uint> lightList : register(t36);       //MAX_CLUSTER_LIGHTS * 16^3
	StructuredBuffer<LightGrid> lightGrid : register(t37);  //16^3

	bool GetClusterIndex(in float2 uv, in float z, inout uint clusterIndex)
	{
		const uint3 clusterSize = SharedData::lightLimitFixSettings.ClusterSize.xyz;

		if (!FrameBuffer::FrameParams.y) // Fix first person lights
			uv = 0.5;

		z = max(z, SharedData::CameraData.y);

		uint clusterZ = log(z / SharedData::CameraData.y) * clusterSize.z / log(SharedData::CameraData.x / SharedData::CameraData.y);
		uint3 cluster = uint3(uint2(uv * clusterSize.xy), clusterZ);

		// Bounds validation to prevent out-of-range cluster indices
		if (any(cluster >= clusterSize))
			return false;

		clusterIndex = cluster.x + (clusterSize.x * cluster.y) + (clusterSize.x * clusterSize.y * cluster.z);
		return true;
	}

	// Copyright 2019 Google LLC.
	// SPDX-License-Identifier: Apache-2.0

	// Polynomial approximation in GLSL for the Turbo colormap
	// Original LUT: https://gist.github.com/mikhailov-work/ee72ba4191942acecc03fe6da94fc73f

	// Authors:
	//   Colormap Design: Anton Mikhailov (mikhailov@google.com)
	//   GLSL Approximation: Ruofei Du (ruofei@google.com)

	// See also: https://ai.googleblog.com/2019/08/turbo-improved-rainbow-colormap-for.html

	float3 TurboColormap(float x)
	{
		const float4 kRedVec4 = float4(0.13572138, 4.61539260, -42.66032258, 132.13108234);
		const float4 kGreenVec4 = float4(0.09140261, 2.19418839, 4.84296658, -14.18503333);
		const float4 kBlueVec4 = float4(0.10667330, 12.64194608, -60.58204836, 110.36276771);
		const float2 kRedVec2 = float2(-152.94239396, 59.28637943);
		const float2 kGreenVec2 = float2(4.27729857, 2.82956604);
		const float2 kBlueVec2 = float2(-89.90310912, 27.34824973);

		x = saturate(x);
		float4 v4 = float4(1.0, x, x * x, x * x * x);
		float2 v2 = v4.zw * v4.z;
		return float3(
			dot(v4, kRedVec4) + dot(v2, kRedVec2),
			dot(v4, kGreenVec4) + dot(v2, kGreenVec2),
			dot(v4, kBlueVec4) + dot(v2, kBlueVec2));
	}

	bool IsLightIgnored(Light light)
	{
		if (light.lightFlags & LightLimitFix::LightFlags::Shadow)
		{
			return !(ShadowBitMask & (1 << light.shadowLightIndex));
		}

		bool lightIgnored = false;
		if ((light.lightFlags & LightFlags::PortalStrict) && RoomIndex >= 0) {
			lightIgnored = true;
			int roomIndex = RoomIndex;
			[unroll] for (int flagsIndex = 0; flagsIndex < 4; ++flagsIndex)
			{
				if (roomIndex < 32) {
					if (((light.roomFlags[flagsIndex] >> roomIndex) & 1) == 1) {
						lightIgnored = false;
					}
					break;
				}
				roomIndex -= 32;
			}
		}
		return lightIgnored;
	}
}
