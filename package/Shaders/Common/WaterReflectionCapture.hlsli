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
// Includer contract: Common/FrameBuffer.hlsli, (53j) Common/Color.hlsli (DistantColor).
#include "Common/ReflectionOwner.hlsli"  // (53p) Reflection Owner palette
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
	// (128 = WaterReflectionChain::kFlagMarchClean, 53h)
	static const uint kFlagDistantCapture = 256u;  // (53j) "Off-screen Distant Reflections: Use Capture" (DistantColor, EngineWeight, the RT miss rule)
	// (53p) "Water: One Clean Path" with layer (1) active this frame: the chain's remainder (RT misses = sky / range end, no ray) is the engine
	// cube (far LOD + sky) outdoors, never picked by parallax (EngineWeight = 1); indoors Dynamic Cubemaps (the engine draws no cube there).
	static const uint kFlagRTClean = 512u;
	static const float kLoadedRadius = 10240.0;    // UpdateCubemapCS's position.w limit (4096 x 2.5, the loaded cells): past it only LOD

	static const float kMinWeight = 0.25;  // raw.a below this: never (or barely) captured, no information

	uint Flags()
	{
		return Params[0].Flags;
	}

	/// (53p) "Reflection Owner": the water's debug colours in ReflectionOwner's palette (debug sub-mode 3 in Reserved.y bits 12-13, set by
	/// WaterReflections.cpp with the source view, RT or not).
	bool OwnerView()
	{
		return ((Params[0].Reserved.y >> 12) & 3u) == 3u;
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
		[branch] if (a_flags & kFlagRTClean)
			weight = 1.0;  // (53p) the clean path: no parallax selection (one exit: fxc X4000)
		else if ((a_flags & kFlagParallax) && (a_flags & kFlagCaptureValid))
		{
			const Texel t = Fetch(a_R);
			weight = 1.0;
			[branch] if (t.weight >= kMinWeight)
			{
				const float d = length(t.P - Params[0].CaptureOffset.xyz);
				const float k = Params[0].ParallaxRatio;
				weight = d >= 0.5 * FarDistance() ? 0.0 : 1.0 - smoothstep(0.5 * k, k, d / max(length(a_W), 1.0));
				// (53j) "Off-screen Distant Reflections: Use Capture": the engine cubemap holds only sky and LOD, so it cannot show a cliff or a
				// tree of the loaded cells at all. Content within the loaded radius keeps Dynamic Cubemaps unless it is nearer than ~2x the
				// water's distance (misplaced by more than ~27 deg); content past it (LOD, which the engine cube has too, live) takes the engine
				// cubemap below a ratio of 5 as the brief asks. Sky: unchanged.
				[branch] if ((a_flags & kFlagDistantCapture) && d < 0.5 * FarDistance())
				{
					const float ratio = d / max(length(a_W), 1.0);
					weight = d > kLoadedRadius ? 1.0 - smoothstep(2.5, 5.0, ratio) : 1.0 - smoothstep(1.0, 2.0, ratio);
				}
			}
		}
		return weight;
	}

	float SmoothBumpStep(float a_edge0, float a_edge1, float a_x)  // UpdateCubemapCS's smoothbumpstep
	{
		float x = 1.0 - abs(saturate((a_x - a_edge0) / (a_edge1 - a_edge0)) - 0.5) * 2.0;
		return x * x * (3.0 - x - x);
	}

	/// (53j) "Off-screen Distant Reflections: Use Capture" (Water.hlsl's cubemap fallback, every branch incl. the hand-off): Dynamic Cubemaps'
	/// finished cube loses a texel's own colour when the texel is off screen and its content is farther than its keep band (UpdateCubemapCS
	/// multiplies the stored colour by smoothbumpstep(0, 2, distance / 1000 units) at every capture: 0 from 2000 units on); InferCubemapCS
	/// then fills it with blurred neighbours blended toward the engine cubemap (sky and LOD only), so distant cliffs and mountains vanished
	/// from the water when looking down. There the raw capture colour (raw / raw.a: what the screen showed last time that direction was on
	/// screen) is used, as a bilinear over the 2 x 2 nearest texels of the same surface (weights 0 for texels never captured or showing a
	/// different surface). Unchanged: texels on screen now (fresh), never captured, sky, and content within 1000 units. a_dc = the cube colour
	/// as Water.hlsl sampled it (IrradianceToGamma units), a_R = the reflected direction. Off / no capture: a_dc.
	float3 DistantColor(float3 a_dc, float3 a_R)
	{
		float3 result = a_dc;
		const uint flags = Flags();
		// On screen now (UpdateCubemapCS's rule for the texel showing a_R): Dynamic Cubemaps has the fresh colour.
		const float3 v = FrameBuffer::WorldToView(a_R, false);
		const bool onScreen = v.z > 0.0 && !FrameBuffer::IsOutsideFrame(FrameBuffer::ViewToUV(v, false));
		[branch] if ((flags & kFlagChain) && (flags & kFlagDistantCapture) && (flags & kFlagCaptureValid) && !onScreen)
		{
			const uint size = Params[0].CubeSize;
			const float3 a = abs(a_R);
			uint face = 0u;
			float2 sc = 0.0;
			float ma = 1.0;
			[flatten] if (a.x >= a.y && a.x >= a.z)
			{
				face = a_R.x > 0.0 ? 0u : 1u;
				ma = a.x;
				sc = float2(a_R.x > 0.0 ? -a_R.z : a_R.z, -a_R.y);
			}
			else if (a.y >= a.z)
			{
				face = a_R.y > 0.0 ? 2u : 3u;
				ma = a.y;
				sc = float2(a_R.x, a_R.y > 0.0 ? a_R.z : -a_R.z);
			}
			else
			{
				face = a_R.z > 0.0 ? 4u : 5u;
				ma = a.z;
				sc = float2(a_R.z > 0.0 ? a_R.x : -a_R.x, -a_R.y);
			}
			// Texel i of a face shows st = i / size (TexelOf): the bilinear footprint starts at floor(st x size).
			const float2 f = (0.5 * sc / max(ma, 1e-20) + 0.5) * (float)size;
			const int2 i0 = int2(floor(f));
			const float2 w = f - floor(f);
			const int2 nearest = clamp(int2(floor(f + 0.5)), 0, (int)size - 1);
			const float4 rawC = Raw.Load(int4(nearest, (int)face, 0));
			const float3 Pc = Position.Load(int4(nearest, (int)face, 0)).xyz * (1000.0 * rcp(max(rawC.a, 1e-3)));
			const float dc = length(Pc - Params[0].CaptureOffset.xyz);
			// How much of its own colour the cube kept there (UpdateCubemapCS: the stored distance |pos| ~ raw.a x distance / 1000).
			const float dk = rawC.a * dc * 0.001;
			const float keep = dk < 1.0 ? 1.0 : SmoothBumpStep(0.0, 2.0, dk);
			// Never captured (the engine cubemap's fill is all there is), sky, or kept: unchanged.
			[branch] if (rawC.a >= kMinWeight && dc < 0.5 * FarDistance() && keep < 1.0)
			{
				float3 sum = 0.0;
				float sumW = 0.0;
				[unroll] for (uint k = 0u; k < 4u; ++k)
				{
					const int2 o = int2(k & 1u, k >> 1);
					const int2 c = clamp(i0 + o, 0, (int)size - 1);
					const float4 raw = Raw.Load(int4(c, (int)face, 0));
					const float3 P = Position.Load(int4(c, (int)face, 0)).xyz * (1000.0 * rcp(max(raw.a, 1e-3)));
					const float bw = (o.x ? w.x : 1.0 - w.x) * (o.y ? w.y : 1.0 - w.y);
					const float same = raw.a >= kMinWeight && length(P - Pc) <= 0.05 * dc + 64.0 ? 1.0 : 0.0;
					sum += max(raw.rgb, 0.0) * (rcp(max(raw.a, 1e-3)) * bw * same);
					sumW += bw * same;
				}
				const float3 capture = sumW > 1e-4 ? sum / sumW : max(rawC.rgb, 0.0) / rawC.a;
				result = lerp(Color::IrradianceToGamma(capture), a_dc, keep);
			}
		}
		return result;
	}
}

#endif
