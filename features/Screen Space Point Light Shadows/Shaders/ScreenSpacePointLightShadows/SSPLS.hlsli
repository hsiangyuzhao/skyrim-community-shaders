#ifndef SSPLS_COMMON
#define SSPLS_COMMON

#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"

namespace ScreenSpacePointLightShadows
{
	/// (46y) Screen-Space Shadows for Non-RT Casters: is the visible surface at this screen UV a ray-traced caster? The point-light
	/// trace marks it in bit 7 of the 4th byte of its per-pixel source ids (RayTracing/PointLightShadows.hlsli Sources, included
	/// before this file). False where nothing was traced (outside its area, no light near) and without Ray Tracing.
	bool IsRtCaster(float2 a_uv, uint a_eyeIndex)
	{
#if defined(RT_POINT_LIGHT_SHADOWS_HLSLI)
		const int3 texel = SharedData::ConvertUVToSampleCoord(saturate(a_uv), a_eyeIndex);
		return (uint(RTPointShadows::Sources.Load(texel).w * 255.0 + 0.5) & 0x80u) != 0u;
#else
		return false;
#endif
	}

	// (45 SSPLS) Switches packed into SSPLSSettings.Enable (the struct size is pinned by the
	// FeatureData layout); C++ sends Enable = 0 when the feature is off, so `Enable != 0` still
	// means "on" in Lighting.hlsl / Water.hlsl.
	namespace SettingFlags
	{
		static const uint Enable = (1 << 0);
		// (47o) Bits 1, 2 (Fixed Math, Stable Noise; 45o), 4 (Skip on Translucent Surfaces, 47h), 5 (Skip Weak Lights), 6 (Smarter
		// Steps) and 7 (Skip SSPLS on Water; 47k) are permanent and no longer read; the C++ still sets them (reserved).
		static const uint CoverageView = (1 << 3);  // (46y) Ray Tracing debug view SSPLS Coverage, drawn by Lighting.hlsl
		static const uint MaxLightsShift = 8;       // (47k) bits 8-11: Max Shadowed Lights per Pixel (0 = unlimited)
		// (50p) "Only Where Ray Tracing Has No Answer" is on AND ray-traced point-light shadows are on (C++ sets it only then; off: every
		// path below is exactly 50o's). R2 / R3 / R4 read it here; R1 is the light tags themselves (RayTracing.cpp PreparePointLights).
		static const uint RtNoAnswerOnly = (1 << 12);
	}

	/// (47k) Max Shadowed Lights per Pixel (1..7; 0 = unlimited, 47j).
	uint MaxShadowedLights()
	{
		return (SharedData::ssplsSettings.Enable >> SettingFlags::MaxLightsShift) & 0xFu;
	}

	/// (50p) "SSPLS: Only Where Ray Tracing Has No Answer" (see SettingFlags::RtNoAnswerOnly).
	bool RtNoAnswerOnly()
	{
		return (SharedData::ssplsSettings.Enable & SettingFlags::RtNoAnswerOnly) != 0u;
	}

	// (50p) R3: the tag of an engine spot shadow light / window beam whose shadow mask channel Ray Tracing writes this frame (PointMaskCS)
	// carries its source + 1 in bits 24-30 (RayTracing/PointLights.h kTagMaskSourceShift; set only while RtNoAnswerOnly is on). Spot lights
	// have no source in the low bits: Lighting reads their mask channel (traced visibility x cone), not RTPointShadows::Get.
	static const uint kTagMaskSourceShift = 24u;

	/// (50p) This pixel's point-light trace, read once per pixel for the light budget's ranking pre-pass (R2) and the light loop (R3).
	/// The slot 4 - 5 ids and the remainder sample are read only for a light that is not in slots 0 - 3 and whose tag asks for them
	/// (the same texel the light loop's RTPointShadows::Get reads for that light; kept out of this struct so it stays loop-invariant).
	struct RtPixel
	{
		uint4 ids;     // slots 0 - 3: source + 1 (RTPointShadows::Sources)
		bool surface;  // the shaded fragment is the depth buffer's surface (RTPointShadows::Get's 2 % + 4 units test)
		bool valid;    // read at all (false: no light is taken as answered by RT, every path as 50o)
	};

	RtPixel NoRtPixel()
	{
		RtPixel p;
		p.ids = 0u;
		p.surface = false;
		p.valid = false;
		return p;
	}

	RtPixel LoadRtPixel(float2 a_position, float2 a_screenUV, float a_viewDepth, uint a_eyeIndex)
	{
		RtPixel p = NoRtPixel();
#if defined(RT_POINT_LIGHT_SHADOWS_HLSLI)
		const int3 pixel = int3(int2(a_position), 0);
		p.ids = uint4(RTPointShadows::Sources.Load(pixel) * 255.0 + 0.5) & RTPointShadows::kSourceMask;
		p.surface = abs(SharedData::GetScreenDepth(a_screenUV, a_eyeIndex) - a_viewDepth) <= a_viewDepth * 0.02 + 4.0;
		p.valid = true;
#endif
		return p;
	}

	/// (50p) Does Ray Tracing answer this light's shadow at this pixel, so that Screen Space Point Light Shadows are not marched for it?
	///   R1: a light with a source in the pixel's slots (0 - 5) or the remainder ratio (non-native, kRemainder): exactly the cases where
	///       RTPointShadows::Get returns true (cases A / B / D of the 50p analysis) -- but only indoors: outdoors the tag keeps
	///       kSSPLSNonRT (grass / terrain / LOD are not in the ray tracer's scene, so SSPLS still shadows those, with contact length 0)
	///       and the light is not skipped here.
	///   R3: an engine spot shadow light / window beam whose mask channel holds the traced visibility at this pixel (PointMaskCS: its
	///       source in the pixel's slots 0 - 5; case F, double shadow before).
	/// Precedent: UE5 MegaLights / Contact Shadows (the screen-space ray only bridges what the ray-traced ray cannot see) and FidelityFX
	/// Hybrid Shadows (screen / ray-traced classification per pixel: a pixel gets one answer, not two multiplied).
	bool RtSkips(uint a_tag, RtPixel p, float2 a_position, float2 a_screenUV)
	{
		bool skip = false;
#if defined(RT_POINT_LIGHT_SHADOWS_HLSLI)
		const uint source = a_tag & RTPointShadows::kSourceMask;
		const uint maskSource = (a_tag >> kTagMaskSourceShift) & RTPointShadows::kSourceMask;
		const uint wanted = source != 0u ? source : maskSource;
		// Outdoors (kSSPLSNonRT): an answered light still runs SSPLS for the non-RT casters (R1); a mask source is never outdoors.
		const bool candidate = source != 0u ? (a_tag & RTPointShadows::kSSPLSNonRT) == 0u : maskSource != 0u;
		[branch] if (p.valid && p.surface && candidate && !((a_tag & RTPointShadows::kSplit) && a_screenUV.x >= 0.5))
		{
			const int3 pixel = int3(int2(a_position), 0);
			bool traced = any(p.ids == wanted.xxxx);
			[branch] if (!traced && (a_tag & RTPointShadows::kWide))
			{
				const uint2 wideIds = uint2(RTPointShadows::WideSlots.Load(pixel).xy * 255.0 + 0.5) & RTPointShadows::kSourceMask;
				traced = wideIds.x == wanted || wideIds.y == wanted;
			}
			[branch] if (!traced && source != 0u && (a_tag & RTPointShadows::kRemainder) && !(a_tag & RTPointShadows::kNative))
				traced = RTPointShadows::RemainderVisibility.Load(pixel).y > (15.5 / 255.0);
			skip = traced;
		}
#endif
		return skip;
	}

	/// (47k) How much one light matters at this pixel for the light budget: its colour's luminance (with falloff and fade) x N.L.
	/// No texture reads (the same value in the scoring pre-pass and the lighting loop).
	float LightScore(float3 a_lightColor, float a_lightAngle)
	{
		return dot(max(a_lightColor, 0.0), float3(0.2126, 0.7152, 0.0722)) * saturate(a_lightAngle);
	}

	/// (47k) Keeps the eight largest scores, descending, in a (first four) and b (next four).
	void InsertScore(inout float4 a, inout float4 b, float x)
	{
		float t;
		[unroll] for (uint i = 0; i < 4; ++i)
		{
			t = max(a[i], x);
			x = min(a[i], x);
			a[i] = t;
		}
		[unroll] for (uint j = 0; j < 4; ++j)
		{
			t = max(b[j], x);
			x = min(b[j], x);
			b[j] = t;
		}
	}

	/// (47k) The i-th largest score (0-based, i < 8).
	float ScoreAt(float4 a, float4 b, uint i)
	{
		const uint k = i & 3u;
		const float4 sel = float4(k == 0u, k == 1u, k == 2u, k == 3u);
		return dot(i < 4u ? a : b, sel);
	}

	/// (47k) The share of SSPLS strength a light gets from the light budget: 0 = not marched (lit unshadowed by SSPLS), 1 = full.
	/// a_k: the budget (0 = unlimited), a_top / a_next: the budget's last score and the first one past it, a_strongest: the pixel's
	/// strongest. (47o) Skip Weak Lights is permanent.
	float BudgetWeight(float a_score, uint a_k, float a_last, float a_next, float a_strongest)
	{
		float w = 1.0;
		[branch] if (a_k > 0u)
		{
			// In the top K; the ones close to the first light out fade with it (no seam when the set changes).
			w = a_score >= a_last * 0.999 && a_score > 0.0 ? (a_next > 0.0 ? smoothstep(1.0, 1.5, a_score / max(a_next, 1e-30)) : 1.0) : 0.0;
		}
		w *= smoothstep(0.035, 0.07, a_score / max(a_strongest, 1e-8)) * smoothstep(0.001, 0.002, a_score);  // Skip Weak Lights
		return w;
	}

	/// (45 SSPLS) How much one depth comparison says "blocked": 0 in front of the scene surface,
	/// ramping to 1 just behind it, back to 0 past the assumed thickness. Fractional so DLSS can
	/// average the edges instead of seeing 0/1 speckle.
	float HitAmount(float depthDelta, float thickness)
	{
		const float invRamp = 4.0 / thickness;
		return saturate(depthDelta * invRamp) * saturate((thickness - depthDelta) * invRamp);
	}

	/// (45 SSPLS) Fixed Math ray march.
	/// - thickness in view units, independent of the step count: max(0.5 * z * CompareToleranceScale, |dz per step|)
	///   (before: |light.z - pos.z| mixed a direction with a position and was divided by the step count)
	/// - start lifted ~1 pixel footprint towards the light and the camera, hits within 2 px of the receiver skipped
	///   (there is no geometric normal here without changing Lighting.hlsl, so the lift uses those two directions)
	/// - soft shadows: 4 taps, radius from the penumbra (receiver - blocker) / (blocker - light), clamped to 8 px
	/// - occlusion is accumulated as a fraction, casters near the end of the ray weigh less
	/// - smooth fade towards the distance where the caller's step count drops to 0 (no step bands)
	/// - lights with a shadow map only get contact-range shadows (no double darkening)
	/// - (46y) a_rtContact >= 0 (Screen-Space Shadows for Non-RT Casters): an occluder sample that is a ray-traced caster counts
	///   only within a_rtContact units along the ray; the ray tracer has the rest
	float GetShadowFixed(float3 viewPosition, float noiseOffset, float noiseRotation, float offsetAmplitude, float3 toLight, uint steps, float lightRadius, uint a_eyeIndex, bool isShadowCaster, float a_rtContact)
	{
		static const float kShadowCasterContactRange = 24.0;  // game units (~35 cm)
		static const float2 kSoftTaps[4] = { float2(0.85, 0.15), float2(-0.15, 0.85), float2(-0.85, -0.15), float2(0.15, -0.85) };

		const float rayLengthFraction = SharedData::ssplsSettings.RayLength;
		const float distanceToLight = length(toLight);
		if (rayLengthFraction <= 0.0 || distanceToLight < 1.0)
			return 1.0;
		const float3 lightDir = toLight / distanceToLight;

		float rayLength = min(distanceToLight * rayLengthFraction, distanceToLight * 0.95);
		if (isShadowCaster)
			rayLength = min(rayLength, kShadowCasterContactRange);

		const float2 renderSize = SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy;
		const float tanPerPixel = 2.0 / (abs(FrameBuffer::CameraProj[a_eyeIndex][1][1]) * renderSize.y);
		const float receiverZ = viewPosition.z;
		const float footprint = receiverZ * tanPerPixel;

		const float3 toCamera = -normalize(viewPosition);
		const float3 start = viewPosition + (lightDir * 1.5 + toCamera) * footprint;
		const float2 receiverUV = FrameBuffer::ViewToUV(viewPosition, true, a_eyeIndex);

		// (47k) Smarter Steps ((47o) permanent): the part of the ray still on the receiver's own 2 pixels is skipped (its samples were
		// skipped anyway), the steps are at least 2 px apart on screen, the contact rays of shadow-map lights take 2-3 steps.
		float tStart = 0.0;
		uint stepCount = steps;
		{
			const float3 rayEnd = start + lightDir * rayLength;
			[branch] if (rayEnd.z > 1.0)
			{
				const float screenPixels = length((FrameBuffer::ViewToUV(rayEnd, true, a_eyeIndex) - receiverUV) * renderSize);
				if (screenPixels <= 2.0)
					return 1.0;  // the whole ray is on the receiver's own pixels (47j: every sample skipped)
				tStart = rayLength * (2.0 / screenPixels);
				const uint bySize = max(uint(ceil((screenPixels - 2.0) * 0.5)), 1u);
				stepCount = min(steps, isShadowCaster ? min(bySize, screenPixels > 8.0 ? 3u : 2u) : bySize);
			}
		}
		const float stepLength = (rayLength - tStart) / stepCount;
		const float jitter = 0.5 + (noiseOffset - 0.5) * offsetAmplitude;
		const float thicknessScale = 0.5 * SharedData::ssplsSettings.CompareToleranceScale;
		// (50p) R4 "short conservative screen-space ray" (only with Only Where Ray Tracing Has No Answer + RT point lights; what still
		// runs here is the fills / window fills / lights outside the pixel's traced set, and outdoors the non-RT casters):
		//   - thickness kThinUnits + kThinFootprints pixel footprints at the sample's depth, instead of 0.5 x Compare Tolerance Scale x z
		//     (0.2 z with the user's 0.4: 40 units at 2 m, 200 units at 10 m -- every object a wall). kThinUnits = 4 units (~6 cm):
		//     the thin props that make the contact shadows (chair legs, shelf boards, table edges, books: 2 - 6 units); HDRP Contact
		//     Shadows' thickness note: the thickness should match the casters', larger values stretch thin casters' shadows into
		//     slabs. kThinFootprints = 2: the receiver lift (1.5 footprints toward the light + 1 toward the camera, above) and the
		//     half-pixel depth error of a surface sloped up to ~75 degrees (the depth buffer holds the pixel centre's depth).
		//   - the depth change of one step is kept as the floor (as UE's screen-space shadow ray: its compare tolerance follows the
		//     step's depth), so a continuous surface is not stepped over;
		//   - a sample behind the scene's surface by more than that ends the march (no hit): the ray went behind something whose
		//     thickness the depth buffer does not know (UE5 MegaLights: the short screen-space ray stops where it becomes ambiguous;
		//     there the ray-traced ray takes over, here no shadow -- the conservative answer).
		static const float kThinUnits = 4.0;
		static const float kThinFootprints = 2.0;
		const bool shortRay = RtNoAnswerOnly();
		const float stepDepth = abs(lightDir.z) * stepLength;
		const float maxDistance = SharedData::ssplsSettings.MaxDistance;

		const bool soft = SharedData::ssplsSettings.EnableSoftShadows && SharedData::ssplsSettings.SoftShadowScale > 0.0;
		const float sourceSize = lightRadius * SharedData::ssplsSettings.SoftShadowScale * 0.01;
		float2 rotation;
		sincos(Math::TAU * noiseRotation, rotation.y, rotation.x);
		const float2x2 rotationMatrix = float2x2(rotation.x, rotation.y, -rotation.y, rotation.x);

		float occlusion = 0.0;

		[loop] for (uint i = 0; i < stepCount; i++)
		{
			const float t = tStart + (i + jitter) * stepLength;
			const float3 rayPosition = start + lightDir * t;
			if (rayPosition.z <= 1.0)
				break;

			const float2 rayUV = FrameBuffer::ViewToUV(rayPosition, true, a_eyeIndex);
			if (!(rayUV.x >= 0.0 && rayUV.x <= 1.0 && rayUV.y >= 0.0 && rayUV.y <= 1.0))
				break;

			// Still on the receiver's own pixels: anything found here is the surface itself.
			const float2 pixelDelta = (rayUV - receiverUV) * renderSize;
			if (dot(pixelDelta, pixelDelta) < 4.0)
				continue;

			const float sceneZ = SharedData::GetScreenDepth(rayUV, a_eyeIndex);
			if (sceneZ < 16.5 || sceneZ > maxDistance)
				break;

			const float thickness = max(shortRay ? kThinUnits + kThinFootprints * rayPosition.z * tanPerPixel : thicknessScale * rayPosition.z, stepDepth);
			const float depthDelta = rayPosition.z - sceneZ;
			if (shortRay && depthDelta > thickness)
				break;  // (50p) R4: behind a surface of unknown thickness: stop, no hit
			float hit = HitAmount(depthDelta, thickness);
			// (46y) Non-RT casters: past the contact length a traced occluder is the ray tracer's (its soft taps too).
			const bool rtFilter = a_rtContact >= 0.0 && t > a_rtContact;
			[branch] if (rtFilter && hit > 0.0)
			{
				if (IsRtCaster(rayUV, a_eyeIndex))
					hit = 0.0;
			}

			[branch] if (soft && depthDelta > -thickness && depthDelta < 3.0 * thickness)
			{
				// Penumbra width at the receiver = source size * (receiver - blocker) / (blocker - light).
				const float blockerToLight = max(distanceToLight - t, 1.0);
				const float penumbraPixels = min(sourceSize * t / blockerToLight / (rayPosition.z * tanPerPixel), 8.0);
				if (penumbraPixels > 0.5) {
					float taps = hit;
					[unroll] for (uint j = 0; j < 4; j++)
					{
						const float2 tapUV = rayUV + mul(kSoftTaps[j], rotationMatrix) * penumbraPixels / renderSize;
						float tap = HitAmount(rayPosition.z - SharedData::GetScreenDepth(saturate(tapUV), a_eyeIndex), thickness);
						[branch] if (rtFilter && tap > 0.0)
						{
							if (IsRtCaster(tapUV, a_eyeIndex))
								tap = 0.0;
						}
						taps += tap;
					}
					hit = taps * 0.2;
				}
			}

			const float endFade = 1.0 - smoothstep(0.5, 1.0, t / rayLength);  // (47k) the same as (i + jitter) / steps without Smarter Steps
			occlusion = max(occlusion, hit * endFade);
			if (occlusion > 0.95)
				break;
		}

		// The caller's step count reaches 0 at MaxDistance * (1 - 0.5 / StepLimit); fade out before it.
		const float cutoff = maxDistance * (1.0 - 0.5 / max(SharedData::ssplsSettings.StepLimit, 1u));
		const float distanceFade = 1.0 - smoothstep(0.7 * cutoff, 0.98 * cutoff, receiverZ);

		return 1.0 - occlusion * distanceFade;
	}

	/// (45 SSPLS) Stable Noise: the spatial IGN pattern plus a per-frame R1 (golden ratio) offset on the
	/// start jitter only; the soft-tap rotation keeps the spatial pattern. x = start jitter, y = rotation.
	float2 GetStableNoise(float3 viewPosition, uint a_eyeIndex)
	{
		const float2 renderSize = SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy;
		const float2 pixel = floor(FrameBuffer::ViewToUV(viewPosition, true, a_eyeIndex) * renderSize);
		const float spatial = Random::InterleavedGradientNoise(pixel);
		// frac(FrameCount * golden ratio) in 32-bit fixed point (exact for any frame count).
		const float r1 = (float)((SharedData::FrameCount * 2654435769u) >> 8) * (1.0 / 16777216.0);
		return float2(frac(spatial + r1), spatial);
	}

	/// (46y) a_rtContact: see GetShadowFixed (< 0 = every occluder counts, as before).
	float GetShadow(SamplerState s, float3 viewPosition, float noise2D, float3 lightDirectionVS, uint steps, float radius, uint a_eyeIndex = 0, bool isShadowCaster = false, float a_rtContact = -1.0)
	{
		if (steps == 0)
			return 1.0;

		// (45o) Fixed Math and Stable Noise are always on; (47o) the legacy (pre-45) march is gone. s / noise2D: unused (the
		// callers' signature is kept).
		const float2 stable = GetStableNoise(viewPosition, a_eyeIndex);
		return GetShadowFixed(viewPosition, stable.x, stable.y, 0.5, lightDirectionVS, steps, radius, a_eyeIndex, isShadowCaster, a_rtContact);
	}
}
#endif  // SSPLS_COMMON
