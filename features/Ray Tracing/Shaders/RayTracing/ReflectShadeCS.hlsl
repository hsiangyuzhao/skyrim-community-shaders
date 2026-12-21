// (48g) RT reflections, the shading half of the material step: the colour of every traced reflection hit from its surface record, so the
// SSRT specular ray march's gap fill can use a real material colour for hits off screen (instead of the dynamic cubemap guess).
//
// Dispatched right before the SSRT specular ray march (RayTracing::AcquireReflectionGapFill, after the reflection list's wait), at render size,
// only with RT Reflections = Gap Fill, Capture Materials and "Off-screen Hit Color: Material". The game's constant buffers of that pass are
// bound (SharedData b5 / b6, FrameBuffer b12); this pass binds only b0, t0-t15, u0-u2, s0 and unbinds them.
//
// Per traced pixel with a hit (ReflectOut type static / object / cut-out / character / terrain):
//   hit point  = the pixel's surface (this frame's depth, FrameBuffer::CameraViewProjInverse as the trace) + R x the hit distance;
//   albedo     = the material's 128x128 copy at the interpolated texcoord (terrain: the layers' average colours x the quadrant's vertex colour),
//                as ReflectDebugCS's RT Albedo; Color::Diffuse (linear lighting aware);
//   sun        = DirLightColor (as RunGrass / Effect: linear lighting multipliers) x N.L x the trace's sun visibility (ReflectOut bit 9 tested,
//                bit 8 lit; untested = 1); no Physical Sky transmittance, no cloud shadows (approximation);
//   ambient    = Color::Ambient(DirectionalAmbient . N) x Skylighting's diffuse visibility at the hit (as DeferredCompositeCS's
//                ambientSkyVisibility; without its MultiBounceAO tint, without IBL) - approximation;
//   lamps      = Light Limit Fix's light list (every light, no cluster: the hit is usually off screen), the forward path's attenuation
//                (Inverse Square Lighting when the light has it, else 1 - (d / r)^2), x N.L x fade, no shadows (approximation);
//   emissive   = the shape's own emissive colour x multiplier (no glow maps);
//   colour     = albedo x (sun + ambient + lamps) + emissive in the game's lighting space, then Color::IrradianceToLinear - the same space the
//                ray march's screen colour has after IrradianceToLinear (it applies SpecularMult and "Off-screen Hit Brightness").
// (48h) "Material Hits: Glow" (Size.w & kFlagGlow) replaces the emissive line by Lighting.hlsl's own emission (non-PBR path):
//   emit       = Color::EmitColor(EmitColor) (EmitColor = emissive colour x multiplier of OwnEmit, External Emittance - the reference's source
//                colour, refreshed by the CPU as the time of day changes it - or glow-map shapes), x Color::Glowmap(glow texture) for the
//                glow-map technique (its copy in the same pages, Materials[].Glow.x);
//   colour     = Color::Diffuse(albedo) x (sun + ambient + lamps + emit), as Lighting.hlsl's diffuseColor += emitColor; color += diffuseColor
//                x baseColor (the emission is tinted by the texture: stained glass, lamp shades). A glow-map hit whose glow copy is still
//                pending has no material data yet (cubemap path) and fades in from the later of its two copies.
//   Off: exactly 48g's line above (Emissive.rgb is still 48g's own-emit product).
// No fog, no specular of the hit surface, no subsurface / translucency, no wetness (all approximations; "RT Shading vs Screen" measures it).
// Output u0 RGBA16F: rgb the colour, a = how much of it to use (0 = no material data: no attributes, no material, copy pending; fades in over
// Params.x frames once its copy is ready, x Params.y the global fade of the Off-screen Hit Color switch). Untraced / miss pixels: 0.
// Stats (u1, 8 uints, cleared by the CPU each frame): [0] hits with material data, [1] hits without, [2] / [3] / [4] the brightness
// comparison where a hit is also on screen (per 8x8 group: mean shaded / mean screen luminance x 256, summed; groups); (48h) [5] the sum of
// the per-pixel log2(shaded / screen) (each clamped to +-4) x 32 as a signed 32-bit integer (rounded per group, two's complement adds; at
// most 64 x 4 x 32 = 8192 a group, so even a 4K render size stays far inside int32), [6] its pixel count: the geometric mean the panel shows.
// Debug (Size.w & kFlagDebug, u2): "RT Shading vs Screen".
// (53h) "Brightness Fix" (kFlagBrightFix): the direct diffuse as Lighting.hlsl's vanilla path has it - sun and lamps x Linear Lighting's
//   VanillaDiffuseMult (48g left it out: 1 / 0.28 = 3.6x too bright with the user's values), the sun's dirLightMult only outdoors
//   (Lighting: !InInterior), the lamps' attenuation as Lighting computes it (with Inverse Square Lighting loaded, kFlagIsl: its
//   GetAttenuation incl. the 50c Lamp Falloff term; without it 1 - (d / r)^2 for every light). Off: 48g's lines exactly.
// (53h) "Shadows for Off-screen Hits" (kFlagLampShadow): TraceReflectCS traced one shadow ray from the hit to the strongest lamp
//   (ReflectOut bit 11 tested, bit 12 lit; the same score as LampScore below over the same Light Limit Fix list): a blocked strongest
//   lamp adds nothing. LLF's per-object room / shadow-pass masks have no meaning for an off-screen hit: the ray answers that question.
// (53o) "Shading Matches Screen" (F11 > Ray Tracing > Reflections > Advanced; each sub-switch its own flag, all off = 53n exactly):
//   kFlagPbr       True PBR hits (MaterialGpu.Pad bit 0; terrain: bit 7 = the quad uses the True PBR landscape shader, bits 8-13 = which of
//                  its six layers are PBR tiles) take the page colour as Lighting's TRUE_PBR path sees it (no pow 2.2; non-PBR tiles of a
//                  PBR quad GammaToTrueLinear as Lighting does), direct light x PBRLightingCompensation / pi instead of VanillaDiffuseMult,
//                  everything x PBRLightingScale.
//   kFlagScreenAmbient  Lighting.hlsl's forward ambient: DALC (x DALCAmount where IBL applies) + IBL diffuse SH (env probe indoors,
//                  env + sky x skylighting outdoors, IBL's saturation / scale knobs, x DiffuseIBLScale; t18 / t19 = IBL's two SH textures,
//                  kFlagIblBound), the DALC part x MultiBounceAO(albedo, skylighting) as Skylighting::applySkylighting.
//   kFlagVertexColor  the hit instance's average vertex colour (TraceReflectCS: 3 bits of ReflectOut, bits 6 / 14 / 15) x the whole
//                  colour, with Lighting's "brighten skylighting on vertex AO" outdoors.
//   kFlagFoliage   cut-out hits (leaf cards): sun x (saturate(N.L) + kLeafBackLight x saturate(-N.L)); TraceReflectCS traced their sun ray
//                  alpha-tested and from the lit side.
//   kFlagCloud     one cloud-shadow sample on the sun (t20, Cloud Shadows' cube; outdoors with a sky).
// (53o) Statistics: words [8..67] the brightness comparison by hit class (terrain, static, cut-out, object, character, water record) x
//   (not PBR, PBR): per bucket n, sum log2 ratio x 32 (signed), sum ratio (clamped 1/16..16) x 64, n at -4, n at +4; [68] / [69] compared
//   hits whose sun term matters and whose traced sun answer disagrees with what the screen shows (the screen closer to the shadowed than to
//   the lit shading, or the other way round). kFlagWaterOnly dispatches write the debug colour only on water records (the land's is kept).

#include "Common/Color.hlsli"
#include "Common/OctNormal.hlsli"  // (A2) the one decoder per normal format
#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"
#include "Skylighting/Skylighting.hlsli"
#include "DynamicSnow/DynamicSnow.hlsli"  // (53p) Snow: GetCoverage (its cold mask is this pass's own t21 load)

cbuffer ReflectShadeCB : register(b0)
{
	uint4 Size;         // render width, height, frame counter (as MaterialCopy readyFrame), flags (kFlag*)
	float4 Params;      // x fade-in frames, y global fade (0..1), z light count, w (53f) the camera's world z (water heights are absolute)
	float4 LampBound;   // (53k) unused (kept: the C++ constant layout)
	float4 LampParams;  // (53k) x kFlagLampNear: a lamp adding less than this share of the hit's other light (shadowed sun + ambient) is left out
	// (54r F5) The depth prepass's projection (UpscalingCamera::GetDepthCamera): the pixel's surface from its depth and the hit's projection back
	// onto the screen, never the PerFrame bound at this dispatch (a later upload than the one the depth was written with).
	row_major float4x4 DepthInvViewProj;
	row_major float4x4 DepthViewProj;
};

static const uint kFlagSkylighting = 1u, kFlagLights = 2u, kFlagDebug = 4u, kFlagStats = 8u, kFlagSunVisibility = 16u;
static const uint kFlagGlow = 32u;                                           // (48h) "Material Hits: Glow"
static const uint kFlagWater = 64u;  // (53f) water mirror rays in the record: their origin from WaterHeight (t16); bits 8-11 the water stride
static const uint kWaterRecord = 0x400u;  // (53f) ReflectOut bit 10
static const uint kFlagBrightFix = 0x1000u;   // (53h) "Brightness Fix" (bits 8-11 are the water stride)
static const uint kFlagLampShadow = 0x2000u;  // (53h) "Shadows for Off-screen Hits": the strongest lamp's shadow ray (ReflectOut bits 11 / 12)
static const uint kFlagIsl = 0x4000u;         // (53h) Inverse Square Lighting is loaded (Lighting.hlsl compiled with ISL)
// (53k) "Lamps in Reflections: Nearest 16 Only": LampGrid (t17, RayTracing::BuildLampGrid over Light Limit Fix's list): G0 (origin xyz, cell
//   size), G1 (cells x, y, z, total), then one word per cell (first index << 8 | count), then LLF indices. A hit loops over its cell's lamps
//   (every lamp whose radius reaches the cell, LLF order, at most 16): with <= 16 the same lamps as 53j; outside the grid none (the loop's
//   own answer); a lamp under LampParams.x of the hit's shadowed sun + ambient is left out (invisible next to it).
static const uint kFlagLampNear = 0x8000u;
// (53k) "Shading: Skip Hits Seen on Screen": a hit that every consumer takes from the screen (well inside the screen, the scene there at the
//   hit's own distance within half of the strictest consumer's full-weight window, no silhouette within 3 px) is not shaded (output 0). With
//   the brightness statistics on, one pixel of each 2x2 (rotating) is still shaded for them. kFlagSkipWater: water records too (only with the
//   water's Strict On-screen Test, whose direction is the trace's own).
static const uint kFlagSkipOnScreen = 0x10000u, kFlagSkipWater = 0x20000u;
// (53k) "Reflections One Frame Late": kFlagWaterOnly = the dispatch at the water SSR draw shades only this frame's water records (the land's
//   reprojected record was shaded before the march).
static const uint kFlagWaterOnly = 0x40000u;
// (53o) Shading Matches Screen (see the header).
static const uint kFlagPbr = 0x80000u, kFlagScreenAmbient = 0x100000u, kFlagIblBound = 0x200000u, kFlagVertexColor = 0x400000u;
static const uint kFlagFoliage = 0x800000u, kFlagCloud = 0x1000000u;
// (53p) Shading Matches Screen, more sub-switches (each off = 53o): kFlagLeafWrap leaf cards wrapped to the sun (max(N.L lit, 0.5 + 0.5 N.L)),
// kFlagSnow Dynamic Snow's accumulation on the hit (t21 its cold mask), kFlagWetBanks water hits near the water line darkened as Wetness
// Effects' shore wetness, kFlagEmissionScreen the emission as Lighting adds it (glow x diffuse averaged per tap in linear, not x the
// object's average vertex colour), kFlagNearStats the brightness classes count only hits within 2048 units (beyond: fog on screen).
static const uint kFlagLeafWrap = 0x2000000u, kFlagSnow = 0x4000000u, kFlagWetBanks = 0x8000000u, kFlagEmissionScreen = 0x10000000u;
static const uint kFlagNearStats = 0x80u;
static const float kNearStatsDistance = 2048.0;
static const uint kPadPbr = 1u, kPadPbrQuad = 0x80u, kPadPbrLayerShift = 8u;  // (53o) MaterialGpu.Pad (Backend kMatPad*)
static const float kLeafBackLight = 0.4;                                        // (53o) leaf cards lit from behind (translucency)
static const uint kHitCutoutType = 3u;
static const uint kStatsClassBase = 8u, kStatsClassWords = 5u, kStatsSunBase = 68u;  // (53o) word offsets
static const uint kRoughRecord = 0x2000u;  // (53k) ReflectOut bit 13: TraceReflectCS "Lamps Only on Smooth Surfaces" (a rough land pixel's hit)
static const uint kLampTested = 0x800u, kLampLit = 0x1000u;  // (53h) ReflectOut bits 11 / 12
static const uint kEmitOn = 1u, kEmitGlowMap = 2u, kEmitGlowPending = 4u;  // (48h) Materials[].Glow.z (Backend kEmit*)

Texture2D<uint> ReflectOut : register(t0);
Texture2D<uint> ReflectDir : register(t1);
Texture2D<uint> ReflectSurf0 : register(t2);
Texture2D<uint> ReflectSurf1 : register(t3);
struct MaterialGpu
{
	uint Layer;  // global page layer, 0xFFFF = none / pending
	uint Flags;  // 1 terrain, 2 textured, 4 pending
	uint Terrain0;
	uint Terrain1;
	uint Terrain2;
	uint Tint;
	uint ReadyFrame;
	uint Pad;  // (53o) kPadPbr / kPadPbrQuad / PBR layer bits (0 before 53o and with the PBR switch off at capture)
	float4 UvTransform;
	float4 Emissive;  // (48g) rgb own emissive colour x multiplier (OwnEmit only): the Glow switch's off path
	float4 Emit;      // (48h) rgb the emissive colour x multiplier (EmitColor; External Emittance refreshed), w the multiplier
	uint4 Glow;       // (48h) x glow copy layer (0xFFFF none / pending), y its ready frame, z kEmit* flags, w unused (MaterialGpu 96 bytes)
};
StructuredBuffer<MaterialGpu> Materials : register(t4);
Texture2DArray<float4> Page0 : register(t5);
Texture2DArray<float4> Page1 : register(t6);
Texture2DArray<float4> Page2 : register(t7);
Texture2DArray<float4> Page3 : register(t8);
Texture2DArray<float4> Page4 : register(t9);
Texture2DArray<float4> Page5 : register(t10);
Texture3D<sh2> SkylightingProbeArray : register(t11);
Texture2DArray<float3> stbn_vec3_2Dx1D_128x128x64 : register(t12);
struct ShadeLight  // Light Limit Fix's Light (LightLimitFix/Common.hlsli, 96 bytes)
{
	float3 color;
	float fade;
	float radius;
	float invRadius;
	float fadeZone;
	float sizeBias;
	float4 positionWS[2];
	uint4 roomFlags;
	uint lightFlags;
	uint shadowLightIndex;
	uint rtShadow;
	uint pad1;
};
StructuredBuffer<ShadeLight> Lights : register(t13);
Texture2D<float> SceneDepth : register(t14);
Texture2D<float4> ScreenColor : register(t15);
Texture2D<float> WaterHeight : register(t16);  // (53f) last frame's water surface world z (WaterPrepCS RT_REFLECT_WATER), kFlagWater only
StructuredBuffer<uint4> LampGrid : register(t17);  // (53k) kFlagLampNear: the lamp grid (RayTracing::BuildLampGrid)
uint LampGridWord(uint a_index)
{
	const uint4 v = LampGrid[a_index >> 2];
	const uint k = a_index & 3u;
	return k == 0u ? v.x : (k == 1u ? v.y : (k == 2u ? v.z : v.w));
}
Texture2D<sh2> DiffuseIBLTexture : register(t18);     // (53o) IBL's environment probe (SH, R / G / B at x = 0 / 1 / 2), kFlagIblBound
Texture2D<sh2> DiffuseSkyIBLTexture : register(t19);  // (53o) IBL's sky probe
TextureCube<float> CloudShadowsTexture : register(t20);  // (53o) Cloud Shadows' occlusion cube, kFlagCloud
Texture2D<float> SnowColdMaskRT : register(t21);  // (53p) Dynamic Snow's cold-region mask (kFlagSnow with its Cold Map; DynamicSnow::ColdMask is PS-only)
SamplerState LinearWrap : register(s0);

RWTexture2D<float4> ShadeOut : register(u0);
RWByteAddressBuffer Stats : register(u1);
RWTexture2D<unorm float4> DebugColor : register(u2);

static const uint kPageLayers = 256u;  // Backend kMaterialPageLayers
static const uint kMatMarkers = 0xFFF0u;
static const uint kLightDisabled = 1u << 9, kLightInverseSquare = 1u << 10, kLightLinear = 1u << 11;  // LightLimitFix::LightFlags
static const float kIslScaledUnitsSq = 0.8 * 70.0 * 70.0;                                             // InverseSquareLighting::SCALED_UNITS_SQ

groupshared float gsShaded[64];
groupshared float gsScreen[64];
groupshared uint gsCounts[64];
groupshared float gsLog[64];  // (48h) per-pixel log2(shaded / screen), clamped; only where gsShaded >= 0
groupshared float gsRatio[64];  // (53o) shaded / screen (clamped 1/16 .. 16) where gsClass holds a bucket
groupshared uint gsClass[64];  // (53o) the compared pixel's bucket (class x 2 + PBR) | 0x100 at -4 | 0x200 at +4 | 0x400 sun matters | 0x800 sun disagrees; 0xFF none

// (A2) The octahedral decoders are Common/OctNormal.hlsli's (OctDecodeUnorm8, OctDecodeUnorm16): one per storage format.

float3 SamplePage(uint layer, float2 uv, float lod)
{
	const uint page = layer / kPageLayers;
	const float3 at = float3(uv, float(layer % kPageLayers));
	[branch] switch (page)
	{
	case 0u:
		return Page0.SampleLevel(LinearWrap, at, lod).rgb;
	case 1u:
		return Page1.SampleLevel(LinearWrap, at, lod).rgb;
	case 2u:
		return Page2.SampleLevel(LinearWrap, at, lod).rgb;
	case 3u:
		return Page3.SampleLevel(LinearWrap, at, lod).rgb;
	case 4u:
		return Page4.SampleLevel(LinearWrap, at, lod).rgb;
	default:
		return Page5.SampleLevel(LinearWrap, at, lod).rgb;
	}
}

float3 PositionAt(uint2 p, float depth)
{
	const float2 uv = (float2(p) + 0.5) / float2(Size.xy);
	const float4 clip = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0);
	const float4 pos = mul(DepthInvViewProj, clip);  // (54r F5)
	return pos.xyz / pos.w;
}

// (53f) A water mirror ray's origin (ReflectOut bit 10): this frame's view ray through pixel p meets last frame's water height there (or one
// stride away), exactly as TraceReflectCS WaterOrigin found it (the same texture, read before this frame's WaterPrepCS rewrites it).
float3 WaterOriginAt(uint2 p)
{
	const float3 far = PositionAt(p, 0.999999);
	const float3 D = normalize(far);
	const int stride = int(max((Size.w >> 8) & 0xFu, 1u));
	const int2 maxP = int2(Size.xy) - 1;
	float h = WaterHeight[p];
	[branch] if (!(abs(h) < 1e30))
	{
		const int2 offsets[4] = { int2(stride, 0), int2(-stride, 0), int2(0, stride), int2(0, -stride) };
		[unroll] for (uint k = 0u; k < 4u; ++k)
		{
			const float hk = WaterHeight[clamp(int2(p) + offsets[k], int2(0, 0), maxP)];
			if (!(abs(h) < 1e30) && abs(hk) < 1e30)
				h = hk;
		}
	}
	const float rel = abs(h) < 1e30 ? h - Params.w : -1.0;
	return D * (D.z < -1e-4 ? rel / D.z : 0.0);
}

// The hit's albedo (game texture values as stored) and whether it is known (0 = no data / pending). (48h) o_uv / o_lod: where the copy was
// read (the glow copy is read at the same place: Lighting.hlsl samples the glow map with the diffuse texcoord).
// (53o) o_pbr: the hit is shaded like Lighting's TRUE_PBR path (kFlagPbr and a PBR material / a PBR landscape quad); the terrain layers
// of a PBR quad are already in its colour space here (non-PBR tiles GammaToTrueLinear(c / PBRLightingScale), as Lighting.hlsl).
float Albedo(uint s0, MaterialGpu m, float distance, out float3 o_albedo, out float2 o_uv, out float o_lod, out bool o_pbr)
{
	float3 albedo = 0.0;
	float known = 0.0;
	o_uv = 0.0;
	o_lod = 0.0;
	o_pbr = false;
	[branch] if (m.Flags & 1u)
	{
		float3 sum = 0.0;
		float total = 0.0;
		float missing = 0.0;
		const bool pbrQuad = (Size.w & kFlagPbr) && (m.Pad & kPadPbrQuad);
		o_pbr = pbrQuad;
		[unroll] for (uint i = 0u; i < 6u; ++i)
		{
			const uint word = i < 2u ? m.Terrain0 : (i < 4u ? m.Terrain1 : m.Terrain2);
			const uint layer = (i & 1u) ? (word >> 16) : (word & 0xFFFFu);
			const float w = float((s0 >> (5u * i)) & 31u) / 31.0;
			[branch] if (w > 0.0 && layer != 0xFFFFu)
			{
				float3 c = SamplePage(layer, float2(0.5, 0.5), 7.0);
				[branch] if (pbrQuad && !(m.Pad & (1u << (kPadPbrLayerShift + i))))
					c = Color::GammaToTrueLinear(c / Color::PBRLightingScale);  // (53o) a non-PBR tile in the PBR landscape shader
				sum += w * c;
				total += w;
			}
			else
			{
				missing += w;
			}
		}
		const float3 tint = float3(m.Tint & 0xFFu, (m.Tint >> 8) & 0xFFu, (m.Tint >> 16) & 0xFFu) / 255.0;
		albedo = total > 0.0 ? sum / max(total, 1e-6) * tint : 0.0;
		known = total > 0.0 ? total / (total + missing) : 0.0;
	}
	else if (m.Layer != 0xFFFFu)
	{
		float2 uv = f16tof32(uint2(s0 & 0xFFFFu, s0 >> 16));
		uv = uv * m.UvTransform.zw + m.UvTransform.xy;
		if (!all(isfinite(uv)))
			uv = 0.0;
		o_lod = clamp(log2(1.0 + distance / 512.0), 0.0, 6.0);
		o_uv = uv;
		albedo = SamplePage(m.Layer, uv, o_lod);
		known = 1.0;
		o_pbr = (Size.w & kFlagPbr) && (m.Pad & kPadPbr);
	}
	o_albedo = albedo;
	return known;
}

// (48h) Lighting.hlsl's emission (non-PBR): Color::EmitColor(EmitColor) [x Color::Glowmap(glow)] - Color::EmitColor's LIGHTING-only
// form with this material's multiplier instead of the LLPerGeometry constant.
float3 VanillaEmission(MaterialGpu m, float2 uv, float lod)
{
	float3 emit = 0.0;
	[branch] if (m.Glow.z & kEmitOn)
	{
		const float mult = max(m.Emit.w, 0.0);
		emit = max(m.Emit.rgb, 0.0);
		if (SharedData::linearLightingSettings.enableLinearLighting)
			emit = pow(abs(emit / max(mult, 1e-5)), SharedData::linearLightingSettings.emitColorGamma) * mult * SharedData::linearLightingSettings.emitColorMult;
		[branch] if (m.Glow.z & kEmitGlowMap)
		{
			// No usable glow copy (refused texture): no emission rather than an unmasked glow over the whole shape.
			float3 glow = 0.0;
			[branch] if ((m.Glow.x & 0xFFFFu) != 0xFFFFu)
				glow = Color::Glowmap(SamplePage(m.Glow.x & 0xFFFFu, uv, lod));
			emit *= glow;
		}
	}
	return emit;
}

// (53h) The 53g attenuation (Inverse Square flag: its smooth inverse square, else 1 - (d / r)^2): the lamp score's, and the Brightness Fix
// off path's.
float LampAttenuation48g(ShadeLight l, float d)
{
	float attenuation;
	[branch] if (l.lightFlags & kLightInverseSquare)
	{
		const float t = saturate((l.radius - d) * l.fadeZone);
		attenuation = kIslScaledUnitsSq / (d * d + l.sizeBias) * (t * t * (3.0 - 2.0 * t));
	}
	else
	{
		const float f = saturate(d * l.invRadius);
		attenuation = 1.0 - f * f;
	}
	return attenuation;
}

// (53h) Brightness Fix: Lighting.hlsl's attenuation. With ISL: InverseSquareLighting::GetAttenuation (lerp by the flag + the 50c Lamp
// Falloff term, pad1 = half floats t << 16 | t x k); without: 1 - (d / r)^2 for every light (Lighting's !ISL branch).
float LampAttenuationLighting(ShadeLight l, float d)
{
	const float f = saturate(d * l.invRadius);
	const float reg = 1.0 - f * f;
	float attenuation = reg;
	[branch] if (Size.w & kFlagIsl)
	{
		const float t = saturate((l.radius - d) * l.fadeZone);
		const float invSq = kIslScaledUnitsSq * rcp(d * d + l.sizeBias) * (t * t * (3.0 - 2.0 * t));
		// (53i) + Cap Brightness Near Lamps, as InverseSquareLighting::GetAttenuation: inverse-square lights pad1 = the cap (float bits,
		// 0 = none); game-curve lights the sign bit of t = cap at 1.
		const bool invSqLight = (l.lightFlags & kLightInverseSquare) != 0u;
		const uint falloffBits = invSqLight ? 0u : l.pad1;
		float2 falloff = f16tof32(uint2(falloffBits >> 16, falloffBits));
		const float cap = (invSqLight && l.pad1 != 0u) ? asfloat(l.pad1) : (falloff.x < 0.0 ? 1.0 : 3.0e38);
		falloff.x = abs(falloff.x);
		attenuation = min(lerp(reg, invSq, invSqLight ? 1.0 : 0.0) + (falloff.y * invSq - falloff.x * reg), cap);
	}
	return attenuation;
}

// (53o) IBL's diffuse probes (IBL.hlsli GetDiffuseIBL / GetSkyDiffuseIBL with this pass's registers).
float3 EvalProbe(Texture2D<sh2> a_probe, float3 a_dir)
{
	const sh2 shR = a_probe.Load(int3(0, 0, 0));
	const sh2 shG = a_probe.Load(int3(1, 0, 0));
	const sh2 shB = a_probe.Load(int3(2, 0, 0));
	return float3(SphericalHarmonics::SHHallucinateZH3Irradiance(shR, a_dir), SphericalHarmonics::SHHallucinateZH3Irradiance(shG, a_dir),
			   SphericalHarmonics::SHHallucinateZH3Irradiance(shB, a_dir)) /
	       Math::PI;
}

float3 TrimSaturation(float3 a_color, float a_saturation)
{
	return a_saturation == 1.0 ? a_color : Color::Saturation(a_color, a_saturation);
}

// (53o) ImageBasedLighting::GetIBLColor (IBL.hlsli, the SKYLIGHTING overload): interiors the environment probe only; outdoors the
// environment probe + the sky probe's excess x the skylighting visibility (subtract-and-add on the evaluated RGB).
float3 IBLColor(float3 a_rayDir, float a_skylighting)
{
	const float3 envRaw = EvalProbe(DiffuseIBLTexture, a_rayDir);
	const float3 envTerm = TrimSaturation(envRaw, SharedData::iblSettings.EnvIBLSaturation) * SharedData::iblSettings.EnvIBLScale;
	float3 color = envTerm;
	[branch] if (!SharedData::InInterior)
	{
		const float3 skyRaw = max(EvalProbe(DiffuseSkyIBLTexture, a_rayDir) - envRaw, 0.0);
		const float3 skyTerm = TrimSaturation(skyRaw, SharedData::iblSettings.SkyIBLSaturation) * SharedData::iblSettings.SkyIBLScale;
		color = envTerm + skyTerm * a_skylighting;
	}
	return color;
}

// (53o) CloudShadows::GetCloudShadowMult (camera-relative position, Cloud Shadows' cube at t20).
float CloudShadow(float3 a_positionWS)
{
	const float cloudHeight = (2e3 / 1.428e-2) * 0.25;
	const float planetRadius = (6371e3 / 1.428e-2);
	const float3 L = SharedData::DirLightDirection.xyz;
	const float3 q = (a_positionWS + float3(0.0, 0.0, planetRadius)) / (cloudHeight + planetRadius);
	const float b = dot(q, L);
	const float c = dot(q, q);
	float shadow = 1.0;
	[branch] if (c <= 1.0)
	{
		const float dist = (-b + sqrt(max(b * b - c + 1.0, 0.0))) * (planetRadius + cloudHeight);
		const float occlusion = CloudShadowsTexture.SampleLevel(LinearWrap, a_positionWS + dist * L, 0).x;
		shadow = lerp(1.0, 1.0 - occlusion, SharedData::cloudShadowsSettings.Opacity);
	}
	return shadow;
}

// (53o) The vertex-colour factor of the hit (ReflectOut bits 6 / 14 / 15: b = 7 sqrt(1 - luminance), 0 = white).
float VertexColorOf(uint w0)
{
	const uint b = ((w0 >> 14) & 3u) | (((w0 >> 6) & 1u) << 2);
	const float k = float(b) / 7.0;
	return 1.0 - k * k;
}

// (53p) Snow: DynamicSnow::ColdMask with this pass's t21 (the PS version reads t102).
float SnowColdRT(float3 a_positionWS)
{
	const SharedData::DynamicSnowMapData m = SharedData::dynamicSnowMapData;
	const float snowLine = smoothstep(m.SnowLineStart, m.SnowLineEnd, a_positionWS.z);
	float mask = 1.0;
	[branch] if (snowLine < 1.0 && m.MaskSize.x > 0u && m.MaskSize.y > 0u)
	{
		const float2 t = (a_positionWS.xy - m.MaskOrigin) * m.MaskInvTexelSize - 0.5;
		const float2 tf = floor(t);
		const float2 f = t - tf;
		const int2 hi = int2(m.MaskSize) - 1;
		const int2 i0 = clamp(int2(tf), 0, hi);
		const int2 i1 = clamp(int2(tf) + 1, 0, hi);
		const float a = SnowColdMaskRT.Load(int3(i0.x, i0.y, 0));
		const float b = SnowColdMaskRT.Load(int3(i1.x, i0.y, 0));
		const float c = SnowColdMaskRT.Load(int3(i0.x, i1.y, 0));
		const float d = SnowColdMaskRT.Load(int3(i1.x, i1.y, 0));
		mask = lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
	}
	return max(mask, snowLine);
}

// (53p) Snow: Lighting.hlsl's accumulated snow on a hit (non-actor, non-tree path): DynamicSnow::GetCoverage with the hit's normal as both
// normals, its amount x AmountScale (no-LOD fade, the cold map), x the skylighting probes' up visibility squared (outdoors only).
// DynamicSnow::GetCoverage with N as both normals and sky visibility 1, written with one exit (its early return warns X4000 when called inside a branch).
float SnowGetCoverageRT(float3 a_positionWS, float3 N, float a_viewDistance, float a_amount)
{
	const SharedData::DynamicSnowSettings s = SharedData::dynamicSnowSettings;
	const float slope = saturate((N.z - s.NormalThreshold) / max(1.0 - s.NormalThreshold, 1e-3));
	float coverage = 0.0;
	[branch] if (slope > 0.0)
	{
		const float2 q = a_positionWS.xy;
		const float fine = lerp(0.5, DynamicSnow::ValueNoise(q * (1.0 / 37.0)), saturate(1.0 - a_viewDistance / 6144.0));
		const float noise = DynamicSnow::ValueNoise(q * (1.0 / 300.0)) * 0.65 + fine * 0.35;
		const float h = slope * 0.7 + noise * 0.3;
		const float t = 1.1 - a_amount * 1.2;
		coverage = smoothstep(t - 0.1, t + 0.1, h) * saturate(slope * 3.0) * s.MaxCoverage;
	}
	return coverage;
}

float SnowCoverageRT(uint2 p, float3 a_hitPos, float3 N, float a_viewDistance)
{
	const SharedData::DynamicSnowSettings s = SharedData::dynamicSnowSettings;
	float coverage = 0.0;  // one exit (fxc X4000)
	[branch] if ((s.Flags & DynamicSnow::FlagAccumulation) && s.Amount > 0.0 && !SharedData::InInterior)
	{
	const float3 absPos = a_hitPos + FrameBuffer::CameraPosAdjust[0].xyz;
	float scale = 1.0;
	[branch] if (s.Flags & DynamicSnow::FlagNoLodSnow)
	{
		const float2 d = abs(absPos.xy - SharedData::dynamicSnowMapData.LoadedCenter);
		scale = 1.0 - smoothstep(SharedData::dynamicSnowMapData.FadeStart, SharedData::dynamicSnowMapData.FadeEnd, max(d.x, d.y));
	}
	[branch] if ((s.Flags & DynamicSnow::FlagColdMap) && scale > 0.0)
		scale *= SnowColdRT(absPos);
	const float amount = s.Amount * scale;
	[branch] if (amount > 0.0)
	{
	coverage = SnowGetCoverageRT(absPos, N, a_viewDistance, amount);
	[branch] if (coverage > 0.0 && (Size.w & kFlagSkylighting))
	{
		const sh2 skySH = Skylighting::sampleNoBias(SharedData::skylightingSettings, SkylightingProbeArray, a_hitPos + N * Skylighting::CELL_SIZE);
		coverage *= pow(saturate(SphericalHarmonics::Unproject(skySH, float3(0, 0, 1))), 2);
	}
	}
	}
	return saturate(coverage);
}

// (53p) VanillaEmission's emit colour before the glow map (Color::EmitColor with this material's multiplier).
float3 EmitBaseRT(MaterialGpu m)
{
	float3 emit = 0.0;
	[branch] if (m.Glow.z & kEmitOn)
	{
		const float mult = max(m.Emit.w, 0.0);
		emit = max(m.Emit.rgb, 0.0);
		if (SharedData::linearLightingSettings.enableLinearLighting)
			emit = pow(abs(emit / max(mult, 1e-5)), SharedData::linearLightingSettings.emitColorGamma) * mult * SharedData::linearLightingSettings.emitColorMult;
	}
	return emit;
}

// (53p) Emission as on Screen: Lighting.hlsl adds emitColor x glow to the diffuse colour per pixel and multiplies by the base colour, all in
// its lighting space; the averaged 128^2 copies (gamma values averaged per mip, then pow) and their product of averages give 0.45 - 0.70 of
// the per-pixel mean for a window (bright glass where the glow is). Here the mean of the per-tap products: 4 taps at one level finer, each
// Diffuse(base) x Glowmap(glow) (Color:: conversions per tap), x the emit colour; not x the object's average vertex colour (glass vertices
// are white on screen).
// (53p fix) The emission's lod is clamped to kEmitMaxLod: the albedo lod (log2(1 + d / 512)) blurs bright panes and dark leading together
// before the product (and in gamma), which left a window off screen at 0.33 - 0.73 of the screen; the screen shows the panes resolved, so a
// region of reflection pixels averages the per-texel products. With the clamp the taps read copy mip 0 (2 x 2 texels per hit): harness H8,
// the user's Linear Lighting gammas, 0.94 (LL on) / 0.97 (LL off) at 1024 - 15872 u.
static const float kEmitMaxLod = 1.0;
float3 EmissionScreenRT(MaterialGpu m, float2 uv, float lod, float3 emit)
{
	const float fine = max(min(lod, kEmitMaxLod) - 1.0, 0.0);
	const float texel = exp2(fine) / 128.0;
	const float2 offsets[4] = { float2(-0.25, -0.25), float2(0.25, -0.25), float2(-0.25, 0.25), float2(0.25, 0.25) };
	const bool glowMap = (m.Glow.z & kEmitGlowMap) != 0u;
	const bool glowCopy = glowMap && (m.Glow.x & 0xFFFFu) != 0xFFFFu;
	float3 sum = 0.0;
	[unroll] for (uint k = 0u; k < 4u; ++k)
	{
		const float2 at = uv + offsets[k] * texel * 2.0;
		float3 g = 1.0;
		[branch] if (glowMap)
			g = glowCopy ? Color::Glowmap(SamplePage(m.Glow.x & 0xFFFFu, at, fine)) : 0.0;
		sum += Color::Diffuse(SamplePage(m.Layer, at, fine)) * g;
	}
	return sum * 0.25 * emit;
}

// o_litLum / o_shadowLum (53o): the final luminance with the sun fully visible / fully hidden (the statistics' sun check).
float3 ShadeHit(uint2 p, uint w0, float3 hitPos, float3 N, float3 albedo, bool a_pbr, MaterialGpu m, float2 uv, float lod, out float o_litLum, out float o_shadowLum)
{
	// The game's lighting space (as Lighting.hlsl before its output; linear lighting aware through Color::*).
	// (53o) True PBR: the page colour is Lighting's TRUE_PBR base colour (Color::Diffuse of the TRUE_PBR permutation).
	float3 diffuse = a_pbr ? (SharedData::linearLightingSettings.enableLinearLighting ? albedo : Color::TrueLinearToGamma(albedo)) : Color::Diffuse(albedo);
	const bool brightFix = (Size.w & kFlagBrightFix) != 0u;
	// (53h) Brightness Fix: Lighting's rule (dirLightMult only outdoors) and VanillaDiffuseMult on the direct diffuse; off: 48g.
	const float llDirLightMult = (SharedData::linearLightingSettings.enableLinearLighting && !SharedData::linearLightingSettings.isDirLightLinear && !(brightFix && SharedData::InInterior)) ?
	                                 SharedData::linearLightingSettings.dirLightMult :
	                                 1.0;
	// (53o) True PBR direct light: Color::Light x PBRLightingCompensation, Lambert 1 / pi (BRDF::Diffuse_Lambert), no VanillaDiffuseMult.
	const float directMult = brightFix ? (a_pbr ? Color::PBRLightingCompensation / Math::PI : Color::VanillaDiffuseMult()) : 1.0;
	const float3 dirLightColor = Color::DirectionalLight(SharedData::DirLightColor.xyz / max(llDirLightMult, 1e-5), SharedData::linearLightingSettings.isDirLightLinear) *
	                             llDirLightMult;
	float sunVisibility = 1.0;
	if ((Size.w & kFlagSunVisibility) && (w0 & 0x200u))
		sunVisibility = (w0 & 0x100u) ? 1.0 : 0.0;
	[branch] if ((Size.w & kFlagCloud) && !SharedData::InInterior && !SharedData::HideSky && !SharedData::InMapMenu)
		sunVisibility *= CloudShadow(hitPos);  // (53o) as ShadowSampling::GetWorldShadow
	const float nl = dot(N, normalize(SharedData::DirLightDirection.xyz));
	float sunGeometry = saturate(nl);
	[flatten] if ((Size.w & kFlagFoliage) && (w0 & 7u) == kHitCutoutType)
		sunGeometry += kLeafBackLight * saturate(-nl);  // (53o) leaf cards facing away from the sun: lit through
	[flatten] if ((Size.w & kFlagLeafWrap) && (w0 & 7u) == kHitCutoutType)
		sunGeometry = max(sunGeometry, 0.5 + 0.5 * nl);  // (53p) Leaf Wrap: a card's normal is not the canopy's (half-Lambert)
	float3 light = dirLightColor * sunGeometry * sunVisibility * directMult;
	const float3 sunUnshadowed = dirLightColor * sunGeometry * directMult;  // (53o) statistics only

	// (53o) Shading Matches Screen: Lighting.hlsl's forward ambient (below); the DALC part gets MultiBounceAO after the lamps.
	const bool screenAmbient = (Size.w & kFlagScreenAmbient) != 0u;
	float3 dalcPart = 0.0;
	float skyDiffuse = 1.0;
	[branch] if (!screenAmbient)
	{
		float3 ambient = Color::Ambient(max(0.0, mul(SharedData::DirectionalAmbient, float4(N, 1.0))));
		[branch] if ((Size.w & kFlagSkylighting) && !SharedData::InInterior)
		{
			// As DeferredCompositeCS's ambientSkyVisibility (folded normal, upward gain, fade at the probe grid's edge, MinDiffuseVisibility).
			const sh2 sh = Skylighting::sample(SharedData::skylightingSettings, SkylightingProbeArray, stbn_vec3_2Dx1D_128x128x64, p, hitPos, N);
			const float3 folded = normalize(float3(N.xy, max(0.0, N.z)));
			float visibility = saturate(SphericalHarmonics::FuncProductIntegral(sh, SphericalHarmonics::EvaluateCosineLobe(folded)) / Math::PI);
			visibility = lerp(1.0, visibility, Skylighting::getFadeOutFactor(hitPos));
			visibility *= 1.0 + saturate(N.z) * (1.0 - SharedData::skylightingSettings.MinDiffuseVisibility);
			ambient *= Skylighting::mixDiffuse(SharedData::skylightingSettings, visibility);
		}
		light += ambient;
	}
	else
	{
		float3 dalc = Color::Ambient(max(0.0, mul(SharedData::DirectionalAmbient, float4(N, 1.0))));
		const bool ibl = (Size.w & kFlagIblBound) && SharedData::iblSettings.EnableDiffuseIBL && (!SharedData::InInterior || SharedData::iblSettings.EnableInterior);
		if (ibl)
			dalc *= SharedData::iblSettings.DALCAmount;
		[branch] if ((Size.w & kFlagSkylighting) && !SharedData::InInterior)
		{
			// Lighting.hlsl: the cosine-lobe visibility at the normal, faded at the probe grid's edge, MinDiffuseVisibility.
			const sh2 sh = Skylighting::sample(SharedData::skylightingSettings, SkylightingProbeArray, stbn_vec3_2Dx1D_128x128x64, p, hitPos, N);
			skyDiffuse = saturate(SphericalHarmonics::FuncProductIntegral(sh, SphericalHarmonics::EvaluateCosineLobe(N)) / Math::PI);
			skyDiffuse = lerp(1.0, skyDiffuse, Skylighting::getFadeOutFactor(hitPos));
			skyDiffuse = Skylighting::mixDiffuse(SharedData::skylightingSettings, skyDiffuse);
		}
		float3 iblColor = 0.0;
		[branch] if (ibl)
			iblColor = Color::IrradianceToGamma(Color::Saturation(IBLColor(-N, skyDiffuse), SharedData::iblSettings.IBLSaturation) * SharedData::iblSettings.DiffuseIBLScale);
		dalcPart = dalc;
		light += dalc + iblColor;
	}
	// (53o) Vertex colour: Lighting.hlsl color *= vertexColor (x 1 + (1 - AO)(1 - skylighting) outdoors), on everything incl. emission.
	[branch] if (Size.w & kFlagVertexColor)
	{
		const float vc = VertexColorOf(w0);
		diffuse *= vc * (SharedData::InInterior ? 1.0 : 1.0 + (1.0 - vc) * (1.0 - skyDiffuse));
	}


	// (53k) Lamps Only on Smooth Surfaces: the trace marked a rough land pixel's record (bit 13, only with that switch): sun + ambient only.
	// (53k) Nearest 16 Only: the lamp grid (t17) gives the lamps whose radius reaches this hit's cell (outside the grid: none, the loop's own
	// answer); the floor is relative to this hit's own shadowed sun + ambient.
	bool lampsHere = (Size.w & kFlagLights) != 0u && !(w0 & kRoughRecord);
	float lampFloor = 0.0;
	uint count = (uint)Params.z;
	bool gridded = false;
	uint gridIndexWord = 0u;
	[branch] if (lampsHere && (Size.w & kFlagLampNear))
	{
		const float4 g0 = asfloat(LampGrid[0]);
		const uint4 g1 = LampGrid[1];
		const int3 cell = int3(floor((hitPos - g0.xyz) / max(g0.w, 1.0)));
		[branch] if (any(cell < 0) || any(cell >= int3(g1.xyz)))
		{
			lampsHere = false;
		}
		else
		{
			const uint cellIndex = (uint(cell.z) * g1.y + uint(cell.y)) * g1.x + uint(cell.x);
			const uint w = LampGridWord(8u + cellIndex);
			gridIndexWord = (2u + ((g1.x * g1.y * g1.z + 3u) >> 2)) * 4u + (w >> 8);
			count = w & 0xFFu;
			gridded = true;
		}
		lampFloor = LampParams.x * Color::RGBToLuminance(max(light, 0.0));
	}
	[branch] if (lampsHere)
	{
		// (53h) Shadows for Off-screen Hits: the strongest lamp (TraceReflectCS's LampScore over the same list) and what it added.
		const bool lampShadow = (Size.w & kFlagLampShadow) && (w0 & kLampTested) && !(w0 & kLampLit);
		float bestScore = 0.0;
		float3 bestLight = 0.0;
		[loop] for (uint k = 0u; k < count; ++k)
		{
			const uint i = gridded ? LampGridWord(gridIndexWord + k) : k;
			const ShadeLight l = Lights[i];
			if (l.lightFlags & kLightDisabled)
				continue;
			const float3 toLight = l.positionWS[0].xyz - hitPos;
			const float d = length(toLight);
			if (d >= l.radius || d <= 1e-3)
				continue;
			const float attenuation48g = LampAttenuation48g(l, d);
			const float attenuation = brightFix ? LampAttenuationLighting(l, d) : attenuation48g;
			const float nl = saturate(dot(N, toLight / d));
			[branch] if (lampShadow)
			{
				// The score is TraceReflectCS's (raw colour, 48g attenuation): the same lamp on both sides.
				const float score = (attenuation48g > 0.0 && nl > 0.0) ? dot(l.color, float3(0.2125, 0.7154, 0.0721)) * l.fade * attenuation48g * nl : 0.0;
				[flatten] if (score > bestScore)
				{
					bestScore = score;
					bestLight = (nl <= 0.0 || attenuation <= 0.0) ? 0.0 : Color::PointLight(l.color, (l.lightFlags & kLightLinear) != 0) * attenuation * l.fade * nl * directMult;
					// (53k) Left out below the floor (not added below): nothing of it to take away either.
					if (lampFloor > 0.0 && Color::RGBToLuminance(bestLight) < lampFloor)
						bestLight = 0.0;
				}
			}
			if (nl <= 0.0 || attenuation <= 0.0)
				continue;
			const float3 lampLight = Color::PointLight(l.color, (l.lightFlags & kLightLinear) != 0) * attenuation * l.fade * nl * directMult;
			[branch] if (lampFloor > 0.0)
			{
				// (53k) Invisible next to the hit's other light: left out (the strongest-lamp choice above already saw it).
				if (Color::RGBToLuminance(lampLight) < lampFloor)
					continue;
			}
			light += lampLight;
		}
		if (lampShadow)
			light = max(light - bestLight, 0.0);  // (53h) the strongest lamp is hidden from the hit
	}
	float3 color;
	[branch] if ((Size.w & kFlagGlow) && (Size.w & kFlagEmissionScreen) && !a_pbr && (m.Glow.z & kEmitOn) && !(m.Flags & 1u) && m.Layer != 0xFFFFu)
		color = diffuse * light + EmissionScreenRT(m, uv, lod, EmitBaseRT(m));  // (53p) Emission as on Screen
	else if (Size.w & kFlagGlow)
		color = diffuse * (light + VanillaEmission(m, uv, lod));  // (48h) Lighting.hlsl: diffuseColor += emitColor; color = diffuseColor x baseColor
	else
		color = diffuse * light + max(m.Emissive.rgb, 0.0);  // 48g
	[branch] if (screenAmbient)
	{
		// (53o) Skylighting::applySkylighting: the DALC part x MultiBounceAO(albedo, skylighting) in linear (IBL's part is not).
		const float3 ambientColor = diffuse * dalcPart;
		color = max(0.0, color - ambientColor) +
		        Color::IrradianceToGamma(Color::IrradianceToLinear(ambientColor) * Color::MultiBounceAO(Color::IrradianceToLinear(diffuse / Color::PBRLightingScale), skyDiffuse));
	}
	if (a_pbr)
		color *= Color::PBRLightingScale;  // (53o) Lighting.hlsl: color.xyz *= PBRLightingScale (TRUE_PBR)
	const float3 sunNow = diffuse * sunUnshadowed * sunVisibility * (a_pbr ? Color::PBRLightingScale : 1.0);
	const float3 sunFull = diffuse * sunUnshadowed * (a_pbr ? Color::PBRLightingScale : 1.0);
	o_litLum = Color::RGBToLuminance(Color::IrradianceToLinear(max(0.0, color - sunNow + sunFull)));
	o_shadowLum = Color::RGBToLuminance(Color::IrradianceToLinear(max(0.0, color - sunNow)));
	return Color::IrradianceToLinear(max(0.0, color));
}

// (53k) Skip Hits Seen on Screen: true only where every consumer gives the screen colour full weight (and so never reads this pixel's shade).
// Land march (SSRT_RTFill): |view-z difference| < 16 u + 3 % with a 2 % border band; water (WaterRT::Fetch, strict): scene in front by less than
// 4 u + 0.5 % and behind by less than 16 u + 3 %, 5 % border band. Here: inside 6 % .. 94 % of the screen, the scene at the projected pixel
// within half of 4 u + 0.25 % of the hit's distance along the view ray (|distance difference| >= |view-z difference|), and the scene 3 px to
// each side within half of 16 u + 3 % (no silhouette there: a neighbour's ray reused from a pixel up to 2 px away lands on the same surface).
bool ClearlyOnScreen(float3 hitPos)
{
	bool ok = false;
	const float4 clip = mul(DepthViewProj, float4(hitPos, 1.0));  // (54r F5)
	[branch] if (clip.w > 1e-4)
	{
		const float3 ndc = clip.xyz / clip.w;
		const float2 uvHit = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
		[branch] if (all(uvHit >= 0.06) && all(uvHit <= 0.94) && ndc.z > 0.0 && ndc.z < 1.0)
		{
			const int2 q = int2(min(uint2(uvHit * float2(Size.xy)), Size.xy - 1u));
			const float d = length(hitPos);
			const float tight = 0.5 * (4.0 + 0.005 * d);
			const float wide = 0.5 * (16.0 + 0.03 * d);
			const int2 maxQ = int2(Size.xy) - 1;
			ok = abs(length(PositionAt(uint2(q), SceneDepth[q])) - d) < tight;
			const int2 offsets[4] = { int2(3, 0), int2(-3, 0), int2(0, 3), int2(0, -3) };
			[unroll] for (uint k = 0u; k < 4u; ++k)
			{
				const uint2 qk = uint2(clamp(q + offsets[k], int2(0, 0), maxQ));
				ok = ok && abs(length(PositionAt(qk, SceneDepth[qk])) - d) < wide;
			}
		}
	}
	return ok;
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
	const uint2 p = dtid.xy;
	const bool inside = all(p < Size.xy);
	float4 shade = 0.0;
	float4 debug = 0.0;
	float shadedLum = -1.0, screenLum = -1.0, logRatio = 0.0;
	uint withMaterial = 0u, without = 0u;
	uint classWord = 0xFFu;  // (53o) the compared pixel's bucket and markers (gsClass)
	float ratioLinear = 0.0;  // (53o) shaded / screen, clamped to 1/16 .. 16
	[branch] if (inside)
	{
		const uint w0 = ReflectOut[p];
		const uint type = w0 & 7u;
		// (53k) One Frame Late: the dispatch at the water SSR draw shades only this frame's water records.
		const bool shadeThis = !(Size.w & kFlagWaterOnly) || (w0 & kWaterRecord);
		[branch] if ((w0 & 0x80u) && type != 0u && type != 6u && shadeThis)
		{
			const float distance = f16tof32(w0 >> 16);
			const float3 R = OctDecodeUnorm16(ReflectDir[p]);
			// (53f) Water mirror rays start on last frame's water plane (Size.w & kFlagWater, t16); land rays on this frame's surface.
			float3 P;
			[branch] if ((Size.w & kFlagWater) && (w0 & kWaterRecord))
				P = WaterOriginAt(p);
			else
				P = PositionAt(p, SceneDepth[p]);
			const float3 hitPos = P + R * distance;
			const uint s1 = ReflectSurf1[p];
			const uint material = s1 & 0xFFFFu;
			float use = 0.0;
			float3 color = 0.0;
			bool pbrHit = false;
			float litLum = 0.0, shadowLum = 0.0;
			// (53k) Skip Hits Seen on Screen (never with the debug view; the statistics keep one pixel of each 2x2, rotating).
			bool skip = false;
			[branch] if ((Size.w & kFlagSkipOnScreen) && !(Size.w & kFlagDebug) && (!(w0 & kWaterRecord) || (Size.w & kFlagSkipWater)))
			{
				const bool statsPixel = (Size.w & kFlagStats) && (p.x & 1u) == (Size.z & 1u) && (p.y & 1u) == ((Size.z >> 1) & 1u);
				skip = !statsPixel && ClearlyOnScreen(hitPos);
			}
			[branch] if (material < kMatMarkers && !skip)
			{
				const MaterialGpu m = Materials[material];
				float3 albedo;
				float2 uv;
				float lod;
				bool pbr;
				float known = Albedo(ReflectSurf0[p], m, distance, albedo, uv, lod, pbr);
				uint readyFrame = m.ReadyFrame;
				[branch] if ((Size.w & kFlagGlow) && (m.Glow.z & (kEmitOn | kEmitGlowMap)) == (kEmitOn | kEmitGlowMap))
				{
					// (48h) A glow-map hit waits for its glow copy too (else it shows as dark glass, then pops): the cubemap path until then,
					// then it fades in from the later of its two copies.
					if (m.Glow.z & kEmitGlowPending)
						known = 0.0;
					else if ((m.Glow.x & 0xFFFFu) != 0xFFFFu && Size.z - m.Glow.y < Size.z - readyFrame)
						readyFrame = m.Glow.y;
				}
				[branch] if (known > 0.0)
				{
					const float fade = saturate(float(Size.z - readyFrame) / max(Params.x, 1.0));
					use = known * fade * Params.y;
					// (53p) Snow: Dynamic Snow's accumulation on the hit's albedo (Lighting: baseColor = lerp(baseColor, SnowColor, coverage)).
					[branch] if (Size.w & kFlagSnow)
					{
						const float snow = SnowCoverageRT(p, hitPos, OctDecodeUnorm8(s1 >> 16), length(hitPos));
						albedo = lerp(albedo, Color::ColorToLinear(SharedData::dynamicSnowSettings.SnowColor), snow);
					}
					// (53p) Wet Banks: a water ray's hit near its own water line takes Wetness Effects' shore darkening (Lighting: shoreFactorAlbedo x
					// MaxShoreWetness, squared; baseColor = lerp(c, pow(c, 1 + porosity x w), 0.5), porosity 1; PBR metals keep theirs: not here).
					[branch] if ((Size.w & kFlagWetBanks) && (Size.w & kFlagWater) && (w0 & kWaterRecord) && !pbr)
					{
						const float range = max(SharedData::wetnessEffectsSettings.ShoreRange, 1e-3);
						const float shore = saturate(1.0 - abs(hitPos.z - P.z) / range);
						const float shoreAlbedo = hitPos.z < P.z ? 1.0 : shore;
						float wet = shoreAlbedo * SharedData::wetnessEffectsSettings.MaxShoreWetness;
						wet *= wet;
						albedo = lerp(albedo, pow(abs(albedo), 1.0 + wet), 0.5);
					}
					color = ShadeHit(p, w0, hitPos, OctDecodeUnorm8(s1 >> 16), albedo, pbr, m, uv, lod, litLum, shadowLum);
					pbrHit = pbr;
				}
			}
			shade = float4(color, use);
			withMaterial = (use > 0.5 && !skip) ? 1u : 0u;
			without = (use > 0.5 || skip) ? 0u : 1u;
			// On screen as well (projected, the depth there is the hit's): the brightness comparison and the debug view.
			[branch] if ((Size.w & (kFlagDebug | kFlagStats)) && use > 0.0)
			{
				const float4 clip = mul(DepthViewProj, float4(hitPos, 1.0));  // (54r F5)
				bool onScreen = false;
				float3 screen = 0.0;
				[branch] if (clip.w > 1e-4)
				{
					const float3 ndc = clip.xyz / clip.w;
					const float2 uvHit = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
					[branch] if (all(uvHit > 0.02) && all(uvHit < 0.98) && ndc.z > 0.0 && ndc.z < 1.0)
					{
						const uint2 q = min(uint2(uvHit * float2(Size.xy)), Size.xy - 1u);
						const float3 Q = PositionAt(q, SceneDepth[q]);
						const float tolerance = 16.0 + 0.03 * length(hitPos);
						onScreen = length(Q - hitPos) < tolerance;
						if (onScreen)
							screen = Color::IrradianceToLinear(max(ScreenColor[q].rgb, 0.0));
					}
				}
				const float a = Color::RGBToLuminance(color);
				[branch] if (onScreen)
				{
					const float b = Color::RGBToLuminance(screen);
					shadedLum = min(a, 64.0);
					screenLum = min(b, 64.0);
					const float rawLog = log2(max(a, 1e-4) / max(b, 1e-4));
					logRatio = clamp(rawLog, -4.0, 4.0);  // (48h) the robust (geometric) mean's sample
					ratioLinear = exp2(logRatio);
					// (53o) The class split: terrain / static / cut-out / object / character, water records their own class; x PBR.
					const uint hitClass = (w0 & kWaterRecord) ? 5u : (type == 5u ? 0u : (type == 1u ? 1u : (type == 3u ? 2u : (type == 2u ? 3u : 4u))));
					classWord = hitClass * 2u + (pbrHit ? 1u : 0u);
					if (rawLog <= -4.0)
						classWord |= 0x100u;
					if (rawLog >= 4.0)
						classWord |= 0x200u;
					// (53o) The sun check: where the sun is at least half of the lit shading and the trace answered (tested), which of lit /
					// shadowed the screen is closer to (in log), against the trace's answer.
					[branch] if ((Size.w & kFlagSunVisibility) && (w0 & 0x200u) && litLum >= 2.0 * shadowLum && litLum > 1e-4)
					{
						classWord |= 0x400u;
						const bool screenLit = abs(log2(max(b, 1e-4) / max(litLum, 1e-4))) < abs(log2(max(b, 1e-4) / max(shadowLum, 1e-4)));
						const bool traceLit = (w0 & 0x100u) != 0u;
						if (screenLit != traceLit)
							classWord |= 0x800u;
					}
					const float ratio = clamp(log2(max(a, 1e-4) / max(b, 1e-4)), -2.0, 2.0);
					// Green = within about 20 %, red = RT brighter, blue = RT darker (full colour at 4x).
					debug = abs(ratio) < 0.25 ? float4(0.1, 0.9, 0.2, 0.75) : (ratio > 0.0 ? float4(1.0, 0.25 * (1.0 - ratio * 0.5), 0.1, 0.4 + 0.2 * ratio) : float4(0.1, 0.35 * (1.0 + ratio * 0.5), 1.0, 0.4 - 0.2 * ratio));
					// (53p) Readout Within 2048 Units: farther hits are drawn but not counted (the screen has their fog, the shading has none).
					[branch] if ((Size.w & kFlagNearStats) && length(hitPos) >= kNearStatsDistance)
					{
						shadedLum = -1.0;
						screenLum = -1.0;
						logRatio = 0.0;
						ratioLinear = 0.0;
						classWord = 0xFFu;
					}
				}
				else
				{
					debug = float4(color / (1.0 + color), 0.55);  // off screen: the shaded colour itself (tone-mapped)
				}
			}
		}
		ShadeOut[p] = shade;
		// (53o) The water SSR draw's dispatch of One Frame Late writes only its own (water) records: the land dispatch's colours stay.
		if ((Size.w & kFlagDebug) && (!(Size.w & kFlagWaterOnly) || (w0 & kWaterRecord)))
			DebugColor[p] = debug;
	}
	[branch] if (Size.w & kFlagStats)
	{
		gsShaded[gi] = shadedLum;
		gsScreen[gi] = screenLum;
		gsCounts[gi] = withMaterial | (without << 16);
		gsLog[gi] = logRatio;
		gsClass[gi] = classWord;
		gsRatio[gi] = ratioLinear;
		GroupMemoryBarrierWithGroupSync();
		[branch] if (gi == 0u)
		{
			float sumA = 0.0, sumB = 0.0, sumLog = 0.0;
			uint n = 0u, counts = 0u;
			for (uint k = 0u; k < 64u; ++k) {
				counts += gsCounts[k];
				if (gsShaded[k] >= 0.0) {
					sumA += gsShaded[k];
					sumB += gsScreen[k];
					sumLog += gsLog[k];
					++n;
				}
			}
			uint previous;
			if (counts & 0xFFFFu)
				Stats.InterlockedAdd(0, counts & 0xFFFFu, previous);
			if (counts >> 16)
				Stats.InterlockedAdd(4, counts >> 16, previous);
			if (n > 0u) {
				Stats.InterlockedAdd(8, uint(round(sumA / float(n) * 256.0)), previous);
				Stats.InterlockedAdd(12, uint(round(sumB / float(n) * 256.0)), previous);
				Stats.InterlockedAdd(16, 1u, previous);
				Stats.InterlockedAdd(20, asuint(int(round(sumLog * 32.0))), previous);  // (48h) signed, two's complement
				Stats.InterlockedAdd(24, n, previous);
			}
		}
		else if (gi <= 12u)
		{
			// (53o) Bucket gi - 1: n, sum log2 x 32 (signed), sum ratio x 64, n at -4, n at +4.
			const uint bucket = gi - 1u;
			uint n = 0u, low = 0u, high = 0u;
			float sumLog = 0.0, sumRatio = 0.0;
			for (uint k = 0u; k < 64u; ++k) {
				const uint c = gsClass[k];
				if ((c & 0xFFu) == bucket) {
					++n;
					sumLog += gsLog[k];
					sumRatio += gsRatio[k];
					low += (c >> 8) & 1u;
					high += (c >> 9) & 1u;
				}
			}
			[branch] if (n > 0u)
			{
				uint previous;
				const uint at = (kStatsClassBase + bucket * kStatsClassWords) * 4u;
				Stats.InterlockedAdd(at, n, previous);
				Stats.InterlockedAdd(at + 4u, asuint(int(round(sumLog * 32.0))), previous);
				Stats.InterlockedAdd(at + 8u, uint(round(sumRatio * 64.0)), previous);
				if (low)
					Stats.InterlockedAdd(at + 12u, low, previous);
				if (high)
					Stats.InterlockedAdd(at + 16u, high, previous);
			}
		}
		else if (gi == 13u)
		{
			// (53o) The sun check: compared hits where it mattered, and where trace and screen disagree.
			uint tested = 0u, disagree = 0u;
			for (uint k = 0u; k < 64u; ++k) {
				const uint c = gsClass[k];
				if ((c & 0xFFu) != 0xFFu) {
					tested += (c >> 10) & 1u;
					disagree += (c >> 11) & 1u;
				}
			}
			uint previous;
			if (tested)
				Stats.InterlockedAdd(kStatsSunBase * 4u, tested, previous);
			if (disagree)
				Stats.InterlockedAdd(kStatsSunBase * 4u + 4u, disagree, previous);
		}
	}
}
