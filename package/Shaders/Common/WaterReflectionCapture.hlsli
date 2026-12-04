#ifndef __WATER_REFLECTION_CAPTURE_HLSLI__
#define __WATER_REFLECTION_CAPTURE_HLSLI__

// (53e) Water Reflection Chain (F11 > Water > Water Effects > Water Reflections): Dynamic Cubemaps' capture as the chain reads it.
// Shared by Water.hlsl ("Choose Cubemap by Parallax", the interior fix, the debug view's cube colours) and
// Common/WaterReflectionChain.hlsli (the water SSR pass: the cubemap march, the pixel-share readout); not included by Lighting.
// Inputs, bound by WaterReflections::OnDraw for the water draws and the engine's water SSR draw, only while the chain is on (unbound:
// Params reads 0, Flags() == 0, and every user of this file takes its 53d path):
//  t115 the capture's positions, t116 its raw colours, both viewed as a 6-slice Texture2DArray (Load: one exact texel, no sampler);
//       outdoors the "with sky" (reflections) capture, indoors the plain capture (the only one that updates there);
//  t117 ParamsData.
// The capture (UpdateCubemapCS): texel (face, x, y) shows direction GetSamplingVector(face, x, y) from the capture eye; its position =
// that point relative to the capture eye x 0.001, its raw colour = (Color::IrradianceToLinear(colour), 1); both lerped by the same
// capture weight, so after a reset (all 0) the first capture leaves pos = 0.5 P and raw.a = 0.5: P = pos / raw.a (exact for static
// content). Never captured: pos = 0, raw.a = 0. Sky (reflections capture only): on the far plane.
// Includer contract: Common/FrameBuffer.hlsli.
namespace WaterCapture
{
	Texture2DArray<float4> Position : register(t115);
	Texture2DArray<float4> Raw : register(t116);
	struct ParamsData
	{
		float4 CaptureOffset;  // xyz = camera eye now - the bound capture's eye (game units)
		uint Flags;
		float ParallaxRatio;  // "Choose Cubemap by Parallax": the Dynamic Cubemaps texel is used when its content is >= this x the water distance
		uint CubeSize;        // capture face size (texels)
		uint Pad0;
		uint4 Reserved;  // (53f) the ray-traced layer's parameters (t118)
	};
	StructuredBuffer<ParamsData> Params : register(t117);

	static const uint kFlagChain = 1u;             // Water Reflection Chain on (t117 is bound only then)
	static const uint kFlagMarch = 2u;             // Cubemap March on and a valid capture at t115 / t116
	static const uint kFlagParallax = 4u;          // Choose Cubemap by Parallax (+ interior fix)
	static const uint kFlagCaptureValid = 8u;      // t115 / t116 hold a capture (positions relative to the eye CaptureOffset names)
	static const uint kFlagCounter = 16u;          // the pixel-share counter is bound (u1, water SSR pass, Diagnostics only)
	static const uint kFlagDynamicCubemaps = 32u;  // Dynamic Cubemaps is loaded (the water's cubemap fallback mixes it in)
	static const uint kFlagRT = 64u;               // (53f) reserved: the ray-traced layer's result is bound at t118

	static const float kMinWeight = 0.25;  // raw.a below this: never (or barely) captured, no information

	uint Flags()
	{
		return Params[0].Flags;
	}

	/// The far plane's distance along the view axis (sky texels sit there).
	float FarDistance()
	{
		float4 p = mul(FrameBuffer::CameraViewProjInverse[0], float4(0.0, 0.0, 1.0, 1.0));
		return max(length(p.xyz / p.w), 1.0);
	}

	/// The capture texel showing direction a_d (any length): the inverse of UpdateCubemapCS's GetSamplingVector (D3D face order; texel i
	/// of a face shows st = i / size, so the nearest texel is round(st x size)).
	int4 TexelOf(float3 a_d, uint a_size)
	{
		const float3 a = abs(a_d);
		uint face;
		float2 sc;
		float ma;
		[flatten] if (a.x >= a.y && a.x >= a.z)
		{
			face = a_d.x > 0.0 ? 0u : 1u;
			ma = a.x;
			sc = float2(a_d.x > 0.0 ? -a_d.z : a_d.z, -a_d.y);
		}
		else if (a.y >= a.z)
		{
			face = a_d.y > 0.0 ? 2u : 3u;
			ma = a.y;
			sc = float2(a_d.x, a_d.y > 0.0 ? a_d.z : -a_d.z);
		}
		else
		{
			face = a_d.z > 0.0 ? 4u : 5u;
			ma = a.z;
			sc = float2(a_d.z > 0.0 ? a_d.x : -a_d.x, -a_d.y);
		}
		const float2 st = 0.5 * sc / max(ma, 1e-20) + 0.5;
		const int2 xy = clamp(int2(floor(st * (float)a_size + 0.5)), 0, (int)a_size - 1);
		return int4(xy, (int)face, 0);
	}

	struct Texel
	{
		float3 P;      // what the texel shows, relative to the capture eye (pos / raw.a)
		float3 color;  // raw colour / raw.a (Color::IrradianceToLinear units)
		float weight;  // raw.a: 0 never captured, 0.5 after the first capture since a reset, -> 1 when converged
	};

	Texel Fetch(float3 a_direction)
	{
		const int4 c = TexelOf(a_direction, Params[0].CubeSize);
		const float4 pos = Position.Load(c);
		const float4 raw = Raw.Load(c);
		const float inv = raw.a > 1e-3 ? rcp(raw.a) : 0.0;
		Texel t;
		t.P = pos.xyz * (1000.0 * inv);
		t.color = raw.rgb * inv;
		t.weight = raw.a;
		return t;
	}

	/// The engine cubemap's share of the water's cubemap fallback (Water.hlsl's DC / engine lerp weight).
	/// "Choose Cubemap by Parallax" on: Dynamic Cubemaps (0) where the capture shows sky in direction a_R, or content at least
	/// ParallaxRatio x the water distance away (the parallax error atan(|W| / d) under ~6 deg at 10); the engine cubemap (1, distant LOD
	/// and sky only) where the content is near compared with the water distance (it would show up misplaced) or the capture never saw that
	/// direction (it holds what the engine cubemap shows there anyway); smooth between 0.5 and 1 x the ratio. Off (or no capture yet):
	/// the 53d rule, by water distance over 1024 units. a_W = the water point relative to the camera, a_R = the reflected direction.
	float EngineWeight(float3 a_W, float3 a_R, uint a_flags)
	{
		float weight = saturate(length(a_W) / 1024.0);
		[branch] if ((a_flags & kFlagParallax) && (a_flags & kFlagCaptureValid))
		{
			const Texel t = Fetch(a_R);
			weight = 1.0;
			[branch] if (t.weight >= kMinWeight)
			{
				const float d = length(t.P - Params[0].CaptureOffset.xyz);
				const float k = Params[0].ParallaxRatio;
				weight = d >= 0.5 * FarDistance() ? 0.0 : 1.0 - smoothstep(0.5 * k, k, d / max(length(a_W), 1.0));
			}
		}
		return weight;
	}
}

#endif
