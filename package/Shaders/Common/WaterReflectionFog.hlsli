#ifndef __WATER_REFLECTION_FOG_HLSLI__
#define __WATER_REFLECTION_FOG_HLSLI__

// (52g) Fog in Water Reflections (F11 > Water > Water Effects > Water Reflections). Shared by Water.hlsl (the cubemap fallback) and
// ISReflectionsRayTracing.hlsl (the screen-space reflection's hits); not included by Lighting. Every reflected colour gets the fog it
// has on screen (camera origin, ISSAOComposite's call), so screen hits, sky hits and both cubemaps join without seams:
//  - sky (the on-screen sky's own fog in that direction): ExponentialHeightFog::GetFog's chain with positionWS on the far plane, the
//    volumetric fog in front (its froxel lookup clamped to a direction in front of the camera for directions behind it) and the game's
//    fog at ISSAOComposite's far amount / far colour / IBL fog colour (a GPU copy of ISSAOComposite's own constants);
//  - geometry at distance d (Dynamic Cubemaps' reflections capture positions; screen hits): the same chain at R x d, i.e. how that object
//    looks on screen.
// Includer contract: Common/Color.hlsli, Common/FrameBuffer.hlsli, Common/SharedData.hlsli, ExponentialHeightFog/ExponentialHeightFog.hlsli
// (EXP_HEIGHT_FOG, with SampColorSampler), IBL/IBL.hlsli when IBL is defined.
// Inputs (WaterReflections::OnDraw binds them only for the engine's water SSR draw and the water draws; slots above the engine's 16):
namespace WaterReflectionFog
{
	TextureCube<float4> CapturePosition : register(t112);  // Dynamic Cubemaps' reflections capture: xyz x 0.001 relative to its capture eye, w = within 10240 units
	Buffer<float4> CompositeFog : register(t113);          // ISSAOComposite PS b2 c0-c3 (GPU copy): FogParam, FogNearColor (w = fade), FogFarColor, CameraNearFar
	struct ParamsData
	{
		float4 CaptureOffset;  // xyz = camera eye now - the capture's eye (game units)
		uint Flags;
		uint3 Pad;
	};
	StructuredBuffer<ParamsData> Params : register(t114);

	static const uint kFlagFogValid = 1u;        // CompositeFog holds ISSAOComposite's constants of this or the previous frame
	static const uint kFlagPositionValid = 2u;   // CapturePosition / CaptureOffset are usable
	static const uint kFlagEngineSkyOnly = 4u;   // the engine cubemap share is fogged only where the capture shows sky
	static const float kMinForward = 0.25;       // directions with dot(R, forward) below this use a clamped froxel lookup and length

	uint Flags()
	{
		return Params[0].Flags;
	}

	/// The camera's forward axis (camera-relative world) and the far plane's distance along it, from the inverse view-projection
	/// ISSAOComposite unprojects with (depth 1 = far plane).
	float3 CameraForward(uint eyeIndex, out float a_farDistance)
	{
		float4 p = mul(FrameBuffer::CameraViewProjInverse[eyeIndex], float4(0.0, 0.0, 1.0, 1.0));
		p.xyz /= p.w;
		a_farDistance = max(length(p.xyz), 1.0);
		return p.xyz / a_farDistance;
	}

	/// The game's fog as ISSAOComposite builds it for a pixel at NDC depth a_depth: colour (lerp of near / far by the amount, the fog class
	/// factor, IBL's fog colour), amount after Color::FogAlpha, fade.
	void CompositeVanillaFog(float a_depth, out float3 a_color, out float a_amount, out float a_fade)
	{
		const float4 fogParam = CompositeFog[0];
		const float4 nearColor = CompositeFog[1];
		const float4 farColor = CompositeFog[2];
		const float4 cameraNearFar = CompositeFog[3];
		const float fogDistanceFactor = (2 * cameraNearFar.x * cameraNearFar.y) / ((cameraNearFar.y + cameraNearFar.x) - (2 * (1.01 * a_depth - 0.01) - 1) * (cameraNearFar.y - cameraNearFar.x));
		const float fogFactor = min(fogParam.w, pow(saturate(fogDistanceFactor * fogParam.y - fogParam.x), fogParam.z));
		a_color = Color::Fog(lerp(nearColor.xyz, farColor.xyz, fogFactor)) * asfloat(SharedData::postProcessingSettings.pad0.x);
#	if defined(IBL)
		if (SharedData::iblSettings.EnableDiffuseIBL && !SharedData::InInterior)
			a_color = ImageBasedLighting::GetFogIBLColor(a_color);
#	endif
		a_amount = Color::FogAlpha(fogFactor);
		a_fade = nearColor.w;
	}

	/// ExponentialHeightFog::GetExponentialHeightFog with the froxel volume and its far-end colour looked up at a_lookupWS (the analytical
	/// fog along a_positionWS). a_lookupWS == a_positionWS: exactly the original.
	float4 HeightFogLookup(float3 a_positionWS, float3 a_lookupWS, float3 a_cameraWS, float3 a_fogColor, uint eyeIndex, float2 a_pixelPosition)
	{
		float excludeDistance = SharedData::exponentialHeightFogSettings.startDistance;
		float4 volumetricFog = float4(0.0, 0.0, 0.0, 1.0);
		bool applied = false;
		[branch] if (ExponentialHeightFog::ShouldApplyVolumetricFog())
		{
			float sceneDepth;
			volumetricFog = ExponentialHeightFog::SampleVolumetricFog(a_lookupWS, eyeIndex, a_pixelPosition, sceneDepth, applied);
			const float rayDistance = length(a_positionWS);
			const float cosAngle = sceneDepth / max(length(a_lookupWS), 1e-4);
			if (applied && cosAngle > 0.001)
				excludeDistance = min(max(excludeDistance, SharedData::volumetricFogSettings.EndDistance / cosAngle), rayDistance);
		}

		float4 analyticalFog = ExponentialHeightFog::GetAnalyticalHeightFog(a_positionWS, a_cameraWS, a_fogColor, excludeDistance);
		[branch] if (applied && PhysLight::On(PhysLight::kFarFog))
		{
			float3 volumeEndColor;
			const float endWeight = ExponentialHeightFog::GetVolumeEndColor(a_lookupWS, eyeIndex, volumeEndColor);
			analyticalFog.rgb = lerp(analyticalFog.rgb, volumeEndColor, endWeight);
		}

		float4 result = analyticalFog;
		[branch] if (applied)
		{
			const float analyticalTransmittance = 1.0 - analyticalFog.w;
			const float combinedTransmittance = volumetricFog.a * analyticalTransmittance;
			const float combinedOpacity = saturate(1.0 - combinedTransmittance);
			const float3 combinedPremultiplied = volumetricFog.rgb + volumetricFog.a * analyticalFog.rgb * analyticalFog.w;
			result = float4(combinedOpacity > 1e-4 ? combinedPremultiplied / combinedOpacity : float3(0.0, 0.0, 0.0), combinedOpacity);
		}
		return result;
	}

	/// ExponentialHeightFog::GetTakeoverFog (a_useVolume = true) with the froxel lookups at a_lookupWS. a_lookupWS == a_positionWS: the original.
	float4 TakeoverFogLookup(float3 a_positionWS, float3 a_lookupWS, float3 a_cameraWS, float3 a_fogColor, float a_fade, uint eyeIndex, float2 a_pixelPosition)
	{
		float excludeDistance = SharedData::exponentialHeightFogSettings.startDistance;
		float weatherStart = 0.0;
		float4 volumetricFog = float4(0.0, 0.0, 0.0, 1.0);
		bool applied = false;
		[branch] if (ExponentialHeightFog::ShouldApplyVolumetricFog())
		{
			float sceneDepth;
			volumetricFog = ExponentialHeightFog::SampleVolumetricFog(a_lookupWS, eyeIndex, a_pixelPosition, sceneDepth, applied);
			const float rayDistance = length(a_positionWS);
			const float cosAngle = sceneDepth / max(length(a_lookupWS), 1e-4);
			if (applied && cosAngle > 0.001) {
				const float volumeEnd = min(SharedData::volumetricFogSettings.EndDistance / cosAngle, rayDistance);
				excludeDistance = min(max(excludeDistance, volumeEnd), rayDistance);
				weatherStart = volumeEnd;
			}
		}

		const float4 heightFog = ExponentialHeightFog::GetAnalyticalHeightFog(a_positionWS, a_cameraWS, a_fogColor, excludeDistance);
		float weatherAmount;
		const float weatherOpacity = WeatherFog::Opacity(a_positionWS, weatherStart, weatherAmount);

		float4 heightFogColored = heightFog;
		float3 directional;
		const float3 baseColor = ExponentialHeightFog::GetInscatteringColor(a_positionWS, a_fogColor, directional);
		float3 weatherColor = (baseColor + directional * WeatherFog::SunTransmittance(0.0)) * a_fade;
		[branch] if (applied && PhysLight::On(PhysLight::kFarFog))
		{
			float3 volumeEndColor;
			const float endWeight = ExponentialHeightFog::GetVolumeEndColor(a_lookupWS, eyeIndex, volumeEndColor);
			heightFogColored.rgb = lerp(heightFogColored.rgb, volumeEndColor, endWeight);
			weatherColor = lerp(weatherColor, volumeEndColor * a_fade, endWeight);
		}

		const float ae = saturate(heightFog.w);
		const float opacity = 1.0 - (1.0 - weatherOpacity) * (1.0 - ae);
		const float share = weatherOpacity + ae;
		float4 result = float4(share > 1e-5 ? (weatherOpacity * weatherColor + ae * heightFogColored.rgb) / share : heightFogColored.rgb, opacity);

		[branch] if (applied)
		{
			const float combinedOpacity = saturate(1.0 - volumetricFog.a * (1.0 - result.w));
			const float3 combinedPremultiplied = volumetricFog.rgb + volumetricFog.a * result.rgb * result.w;
			result = float4(combinedOpacity > 1e-4 ? combinedPremultiplied / combinedOpacity : float3(0.0, 0.0, 0.0), combinedOpacity);
		}
		return result;
	}

	/// ExponentialHeightFog::GetFog (a_useVolume = true) with the froxel lookups at a_lookupWS.
	float4 GetFogLookup(float3 a_positionWS, float3 a_lookupWS, float3 a_fogColor, float a_vanillaAmount, float a_fade, uint eyeIndex, float2 a_pixelPosition)
	{
		const float3 cameraWS = FrameBuffer::CameraPosAdjust[eyeIndex].xyz;
		float4 result;
		[branch] if (WeatherFog::Active())
		{
			result = TakeoverFogLookup(a_positionWS, a_lookupWS, cameraWS, a_fogColor, a_fade, eyeIndex, a_pixelPosition);
		}
		else
		{
			float weatherAmount;
			const float4 heightFog = HeightFogLookup(a_positionWS, a_lookupWS, cameraWS, a_fogColor, eyeIndex, a_pixelPosition);
			result = ExponentialHeightFog::ComposeVanillaFog(heightFog, a_fogColor, a_vanillaAmount, a_fade, weatherAmount);
		}
		return result;
	}

	/// Where the froxel volume is looked up for direction a_R (unit, camera-relative world): a_R itself while it points at least kMinForward
	/// along the view (every on-screen direction does), else a_R turned toward the view axis until it does (off-screen directions in front
	/// are clamped to the screen edge by the lookup itself; this keeps the ones behind the camera valid as well).
	float3 LookupDirection(float3 a_R, float3 a_forward)
	{
		const float d = dot(a_R, a_forward);
		return d >= kMinForward ? a_R : normalize(a_R - d * a_forward + kMinForward * a_forward);
	}

	/// Where along direction a_R the fog is evaluated: positionWS (the analytical path), lookupWS (froxels, far-end colour), the NDC depth of
	/// the game's fog amount.
	struct Query
	{
		float3 positionWS;
		float3 lookupWS;
		float depth;
	};

	/// The on-screen sky in direction a_R: ISSAOComposite's sky pixel (positionWS on the far plane, depth 1).
	Query SkyQuery(float3 a_R, uint eyeIndex)
	{
		float farDistance;
		const float3 forward = CameraForward(eyeIndex, farDistance);
		const float3 lookupDirection = LookupDirection(a_R, forward);
		Query q;
		q.positionWS = a_R * (farDistance / max(dot(a_R, forward), kMinForward));
		q.lookupWS = lookupDirection * (farDistance / max(dot(lookupDirection, forward), kMinForward));
		q.depth = 1.0;
		return q;
	}

	/// An object a_distance units away in direction a_R, as it looks on screen.
	Query GeometryQuery(float3 a_R, float a_distance, uint eyeIndex)
	{
		float farDistance;
		const float3 forward = CameraForward(eyeIndex, farDistance);
		Query q;
		q.positionWS = a_R * a_distance;
		q.lookupWS = LookupDirection(a_R, forward) * a_distance;
		const float4 clip = mul(FrameBuffer::CameraViewProj[eyeIndex], float4(q.lookupWS, 1.0));
		q.depth = saturate(clip.z / max(clip.w, 1e-4));
		return q;
	}

	/// The fog (rgb colour, a opacity) of a query. a_vanilla*: the game's fog when ISSAOComposite's constants are not available.
	float4 Evaluate(Query a_query, uint eyeIndex, float2 a_pixelPosition, float3 a_vanillaColor, float a_vanillaAmount, float a_vanillaFade)
	{
		float3 color = a_vanillaColor;
		float amount = a_vanillaAmount;
		float fade = a_vanillaFade;
		[branch] if (Flags() & kFlagFogValid)
			CompositeVanillaFog(a_query.depth, color, amount, fade);
		return GetFogLookup(a_query.positionWS, a_query.lookupWS, color, amount, fade, eyeIndex, a_pixelPosition);
	}

	/// What Dynamic Cubemaps' reflections capture shows in direction a_R: false = sky (sky texels sit on the far plane; never captured
	/// texels hold 0 and show the engine cubemap's sky / distant land in the capture), true = an object a_distance units from the camera
	/// (w = 1 within 10240 units; w = 0 with a finite position beyond that).
	bool CapturedGeometry(float3 a_R, SamplerState a_sampler, out float a_distance)
	{
		a_distance = 0.0;
		bool geometry = false;
		[branch] if (Flags() & kFlagPositionValid)
		{
			float farDistance;
			CameraForward(0, farDistance);
			const float4 captured = CapturePosition.SampleLevel(a_sampler, a_R, 0);
			const float storedLength = length(captured.xyz) * 1000.0;
			const float distance = length(captured.xyz * 1000.0 - Params[0].CaptureOffset.xyz);
			geometry = captured.w >= 0.5 || (storedLength > 1.0 && distance < 0.9 * farDistance);
			a_distance = distance;
		}
		return geometry;
	}

	/// A screen pixel's colour (non-DR uv, NDC depth) with ISSAOComposite's fog for that pixel: what the pixel will show after the fog,
	/// which the engine's water SSR (it runs before ISSAOComposite) cannot read. Unchanged without ISSAOComposite's constants.
	float3 FogScreenColor(float3 a_color, float2 a_uv, float a_depth, uint eyeIndex)
	{
		float3 result = a_color;
		[branch] if (Flags() & kFlagFogValid)
		{
			float4 positionWS = float4(2.0 * float2(a_uv.x, 1.0 - a_uv.y) - 1.0, a_depth, 1.0);
			positionWS = mul(FrameBuffer::CameraViewProjInverse[eyeIndex], positionWS);
			positionWS.xyz /= positionWS.w;
			float3 color;
			float amount;
			float fade;
			CompositeVanillaFog(a_depth, color, amount, fade);
			float weatherAmount;
			const float4 fog = ExponentialHeightFog::GetFog(positionWS.xyz, FrameBuffer::CameraPosAdjust[eyeIndex].xyz, color, amount, fade, true, eyeIndex, a_uv * SharedData::BufferDim.xy, weatherAmount);
			result = lerp(a_color, fog.rgb, fog.a);
		}
		return result;
	}
}

#endif
