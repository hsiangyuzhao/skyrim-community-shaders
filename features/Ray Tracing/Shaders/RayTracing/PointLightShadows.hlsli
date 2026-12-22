#ifndef RT_POINT_LIGHT_SHADOWS_HLSLI
#define RT_POINT_LIGHT_SHADOWS_HLSLI

// (46b) Ray-traced point-light shadows in the Lighting / Water pixel shaders (define RT_POINT_SHADOWS:
// Ray Tracing is installed; whether it runs is per light, see below).
//
// Light Limit Fix writes each light's tag into Light::rtShadow (RayTracing/PointLights.h): 0 = no
// ray-traced shadow this frame (Ray Tracing off, interior, not selected, the trace did not run), so
// with the feature off every light takes exactly the old path. Otherwise the low 7 bits are the light's
// shadow source + 1; this pixel's trace (TracePointLightsCS + PointDenoiseCS, bound to t40 / t41)
// lists the up to four sources it traced. The light's visibility is used when
//   - its source is among them (the K strongest of this pixel), and
//   - the shaded fragment is the surface that was traced (its depth matches the depth buffer; water,
//     glass and other surfaces drawn after the depth prepass are not).
// Else the light keeps Screen Space Point Light Shadows / its shadow map as before.

#include "Common/SharedData.hlsli"
#include "Common/HistoryReproject.hlsli"  // (stage C) the one same-surface test
#if defined(RT_OWN_LAYER)
#	include "Common/SurfaceIdentity.hlsli"  // (contract S3) whose surface a pixel shows
#endif

namespace RTPointShadows
{
	Texture2D<unorm float4> Visibility : register(t40);  // denoised visibility per slot
	Texture2D<unorm float4> Sources : register(t41);     // per slot: source + 1 (low 7 bits)

	static const uint kSourceMask = 0x7Fu;
	static const uint kNative = 1u << 8;     // an engine shadow-map light: RT replaces its shadow map
	// 1u << 9: (47o) reserved (was kKeepSSPLS, "Keep Screen-Space Contact Shadows", removed); (53p) bit 1 of the tag code below
	static const uint kSplit = 1u << 10;     // debug A/B: RT on the left half of the screen only
	// (46y) Screen-Space Shadows for Non-RT Casters: SSPLS beside RT, an occluder that is a traced caster (Sources.w bit 7 at its
	// pixel, TracePointLightsCS) counts only within the contact length; bits 16-23 = that length in eighths of the trace's start offset.
	static const uint kSSPLSNonRT = 1u << 11;
	// (48a) Lights per pixel 5 - 6 this frame (Ray Tracing sets it in every traced light's tag only then): a light not in slots 0 - 3 is
	// looked up in slots 4 - 5 (WideSlots: xy source + 1, zw denoised visibility). The bit is the same for all lights of the frame, so
	// with K <= 4 the branch is never taken and WideSlots (null then) is never read.
	static const uint kWide = 1u << 14;
	Texture2D<unorm float4> WideSlots : register(t46);
	// (50n) Remainder Ray (Ratio Estimator; Heitz, Hill & McGuire, I3D 2018): this frame's trace also took one ray toward one of the lights that
	// light the pixel but hold none of its slots (picked in proportion to their contribution); PointRemainderCS denoised it into the shadow ratio
	// of those lights' summed light (x; y >= 16 / 255: the pixel had such a sample). A light with a source that is not in the pixel's slots then takes
	// that ratio instead of no shadow / Screen Space Point Light Shadows. Not for engine shadow-map lights (kNative: their shadow map stays
	// their fallback). The bit is the same for all lights of the frame (only set while the remainder runs; t44 is null otherwise).
	// Caveat of the estimator: one ratio for the group's summed light (the weaker lights' colours and directions are not told apart).
	static const uint kRemainder = 1u << 15;
	Texture2D<unorm float4> RemainderVisibility : register(t44);
	// (53p) A light with a low source never carries a mask source (spots only), so bits 24-30 may hold a SECOND source + 1 ("Lights Without
	// a Visible Flame: Give to Nearby Fires": it casts from up to two fires' sources). The 3-bit code in bits 7 / 9 / 31 is then that source's
	// weight, w2 = (code + 1) / 16 (the low source 1 - w2); without a second source it is a window fill light's shadow strength, 1 - code / 7
	// (Window Fill Shadow Strength). Neither (the 53o tags): code 0, no second source = the old result exactly.
	static const uint kSecondShift = 24u;
	uint TagCode(uint a_tag)
	{
		return ((a_tag >> 7u) & 1u) | (((a_tag >> 9u) & 1u) << 1u) | (((a_tag >> 31u) & 1u) << 2u);
	}
	// (53p) "Hair and See-through Surfaces: Own RT Shadow Only": a fragment that is not the depth-prepass surface (every forward permutation,
	// and hair in any pass: drawn after the prepass, the traced depth is the surface behind it) takes the traced visibility only where its
	// own depth (SV_Position.z, the value it would have stored) matches the depth buffer within kOwnTolerance + kOwnTolerancePerUnit x depth:
	// the same surface (decals on it included), not a hair card 1 - 6 units in front of the back it lies on. 53o: 2 % + 4 units of view depth.
#if defined(DEFERRED) && !defined(HAIR)
	static const bool kPrepassSurface = true;
#else
	static const bool kPrepassSurface = false;
#endif
	// (stage C) The tolerance is the row kHROwnSurface of Common/HistoryReproject.hlsli (0.25 + 0.0005 x depth).
	// Light Limit Fix's strict-light flag word (LightLimitFix::StrictFlags) bit for the switch (C++ LightLimitFix::kStrictFlagOwnRtOnly; kept
	// here, not in LightLimitFix.hlsli, so the shaders that do not read it keep their source text).
	static const uint kStrictFlagOwnRtOnly = 4u;
	// (53w) "Hair and Eyes: Shadow of the Surface Just Behind" (C++ LightLimitFix::kStrictFlagNearby; with Own RT Shadow Only).
	static const uint kStrictFlagNearby = 8u;

	// (53aj) "Hair: Own Shadow Rays" (C++ LightLimitFix::kStrictFlagHairOwn; bits 24 - 31 of the strict flags = this frame's hair-layer tag).
	// Ray Tracing traced the hair the camera sees from the hair itself (TraceHairCS): per pixel the nearest drawn hair card's distance from the
	// camera and, per slot of the pixel's point trace (the slots of Sources / t41), the visibility of that slot's source from the card, and the
	// sun's. A fragment that is not the depth-buffer surface takes these where its own distance matches the recorded card (kHairTolerance +
	// kHairTolerancePerUnit x distance) and the entry carries this frame's tag; otherwise (other hair layers, eyes, glass, a light not in the
	// slots 0 - 3, a stale entry) the 53p / 53w rules as before. Slots 4 - 5 and the remainder ratio are not traced from the hair.
	static const uint kStrictFlagHairOwn = 16u;
	// (stage C) The tolerances are the rows kHRHairRecord (0.5 + 0.001 x distance) and kHRHairShell (6 + 0.001 x distance) of
	// Common/HistoryReproject.hlsli.
	static const uint kHairNone = 63u;
	// (53ax) R16G16B16A16_UINT (53aj's R32G32_UINT is not shareable with D3D12: the layer was never created): the two words as 16-bit halves.
	Texture2D<uint4> HairLayer : register(t56);
	uint2 HairLayerLoad(float2 a_position)
	{
		const uint4 h = HairLayer.Load(int3(int2(a_position), 0));
		return uint2(h.x | (h.y << 16u), h.z | (h.w << 16u));
	}

	/// The hair-layer entry of this fragment's pixel (o_bits = its visibility word) when this fragment is the recorded hair card.
	bool HairEntry(uint a_strict, float2 a_position, float3 a_viewPosition, out uint o_bits)
	{
		o_bits = 0xFFFFFFFFu;
		bool found = false;
		[branch] if (!kPrepassSurface && (a_strict & kStrictFlagHairOwn))
		{
			const uint2 entry = HairLayerLoad(a_position);
			const float recorded = asfloat(entry.x & 0xFFFFFF00u);
			const float own = length(a_viewPosition);
			[branch] if ((entry.x & 0xFFu) == (a_strict >> 24u) && recorded > 0.0 && HR_AcceptAt(recorded - own, own, 0.0, kHRHairRecord))  // (stage C) the one test
			{
				o_bits = entry.y;
				found = true;
			}
		}
		return found;
	}

	/// The visibility of source a_source traced from the hair card (slots 0 - 3 of this pixel), if it was.
	bool HairSlotVisibility(uint a_source, uint4 a_ids, uint a_bits, out float o_visibility)
	{
		o_visibility = 1.0;
		bool traced = false;
		[unroll] for (uint k = 0u; k < 4u; ++k)
		{
			const uint b = (a_bits >> (6u * k)) & 63u;
			[flatten] if (!traced && a_ids[k] == a_source && b != kHairNone)
			{
				o_visibility = float(b) / 62.0;
				traced = true;
			}
		}
		return traced;
	}

	/// TagVisibility from the hair card's rays (second source, window fill strength as there).
	bool HairTagVisibility(uint a_tag, uint4 a_ids, uint a_bits, out float o_visibility)
	{
		const uint source = a_tag & kSourceMask;
		const uint second = (a_tag >> kSecondShift) & kSourceMask;
		const uint code = TagCode(a_tag);
		float v1, v2;
		const bool t1 = HairSlotVisibility(source, a_ids, a_bits, v1);
		bool t2 = false;
		v2 = 1.0;
		[branch] if (second != 0u)
			t2 = HairSlotVisibility(second, a_ids, a_bits, v2);
		const float w2 = second != 0u ? float(code + 1u) / 16.0 : 0.0;
		o_visibility = (t1 && t2) ? lerp(v1, v2, w2) : (t1 ? v1 : v2);
		[branch] if (second == 0u && code != 0u)
			o_visibility = 1.0 - (1.0 - o_visibility) * (1.0 - float(code) / 7.0);
		return t1 || t2;
	}

	/// (53aj) The sun's visibility traced from the hair card (Lighting's 47h block), if this fragment is the recorded card and the sun was traced.
	bool HairSun(uint a_strict, float2 a_position, float3 a_viewPosition, out float o_visibility)
	{
		o_visibility = 1.0;
		uint bits;
		bool found = HairEntry(a_strict, a_position, a_viewPosition, bits);
		const uint b = (bits >> 24u) & 63u;
		found = found && b != kHairNone;
		[flatten] if (found)
			o_visibility = float(b) / 62.0;
		return found;
	}


	// (53aj B5) "Skin: Transmission Not Cut by Shadows": the hair pass also traced, from skin pixels (the depth-buffer surface, not hair), each slot's
	// and the sun's TRANSMISSION visibility -- outside occluders (the scene, other actors, for the sun also the casters left to the game's shadow
	// map) block, the receiving character's own body does not (Jimenez et al.'s separable-SSS transmittance: the light crosses the body only).
	// Entry: HairLayer.x = kTransEntry | tag, y as for hair. Read by the Advanced Skin transmittance only; no entry = the 53ag (shadowed) path.
	static const uint kTransEntry = 0x80000000u;

	bool TransEntry(float2 a_position, out uint o_bits)
	{
		o_bits = 0xFFFFFFFFu;
		bool found = false;
		const uint strict = LightLimitFix::StrictFlags;
		[branch] if (kPrepassSurface && (strict & kStrictFlagHairOwn))
		{
			const uint2 entry = HairLayerLoad(a_position);
			[flatten] if (entry.x == (kTransEntry | (strict >> 24u)))
			{
				o_bits = entry.y;
				found = true;
			}
		}
		return found;
	}

	/// The transmission visibility of the light with this tag at this skin pixel (slots 0 - 3), if it was traced.
	bool TransmissionVisibility(uint a_tag, float2 a_position, out float o_visibility)
	{
		o_visibility = 1.0;
		bool found = false;
		uint bits;
		[branch] if ((a_tag & kSourceMask) != 0u && TransEntry(a_position, bits))
		{
			const uint4 ids = uint4(Sources.Load(int3(int2(a_position), 0)) * 255.0 + 0.5) & kSourceMask;
			found = HairTagVisibility(a_tag, ids, bits, o_visibility);
		}
		return found;
	}

	/// The sun's transmission visibility at this skin pixel, if it was traced.
	bool TransmissionSun(float2 a_position, out float o_visibility)
	{
		o_visibility = 1.0;
		uint bits;
		bool found = TransEntry(a_position, bits);
		const uint b = (bits >> 24u) & 63u;
		found = found && b != kHairNone;
		[flatten] if (found)
			o_visibility = float(b) / 62.0;
		return found;
	}

#if defined(RT_OWN_LAYER)
	// (contract S3) A character's own blended and alpha-tested garment is drawn after the depth the shadow rays start from: its fragment borrows the answer
	// of a depth surface. Where that surface is the wearer's own, its rays crossed the garment and multiplied their light by 1 - strength x coverage
	// (src Visibility.hlsli VisClothBlocks); the light that reaches the fragment is the borrowed one without that factor, at most 1. Any other
	// answer -- another character's or the world's surface, the engine's shadow map, an unshadowed remainder -- never had it and stays as it is.
	// WithoutOwnLayer is THE only division, and it asks first whose surface the answer's pixel shows (Common/SurfaceIdentity.hlsli: the word the
	// receiving surface's entry made this frame, which a filled pixel shares with its donor); no distance or depth takes part. The sun (Lighting:
	// SunWithoutOwnLayer) and the lamps (SlotVisibility: LampWithoutOwnLayer, for every slot, the remainder and each of the five points) pass it
	// their ray-traced part alone. Lighting defines RT_OWN_LAYER for its forward alpha-tested permutations that can be such a garment.
	// Bound together by RayTracing::BindOwnLayer on frames that traced such a garment, else unbound: they read 0, nothing is taken off.
	Texture2D<uint> LayerSurface : register(t68);        // the surface identity of the depth buffer's pixels
	StructuredBuffer<uint4> LayerTable : register(t69);  // OwnLayer.h: [0] this frame's strengths; [source + 1] that lamp's position, carrier and strength
	static const uint kLayerKeyMask = 0x1FFFu;     // OwnLayer.h: the wearer's / the carrier's key
	static const uint kLayerSun = 1u << 13u;       // the draw: every sun ray of its wearer's surfaces met it
	static const uint kLayerCarried = 1u << 14u;   // the draw: a hand part or a held item (the wearer's carried group)
	static const uint kLayerHeld = 1u << 13u;      // the lamp: held in its carrier's hand (Visibility.hlsli kCarriedHand)
	static uint g_layer = 0u;                      // this draw's word (0: no such garment)
	static float g_layerAlpha = 0.0;
	static float3 g_layerPosition = 0.0;           // the fragment, camera-relative

	void OwnLayerBegin(uint a_extraDescriptor, float a_alpha, float3 a_position)
	{
		g_layer = a_extraDescriptor >> 17u;  // State::ExtraShaderDescriptors::OwnLayer
		g_layerAlpha = saturate(a_alpha);
		g_layerPosition = a_position;
	}
	/// The ray-traced visibility a_visibility of pixel a_pixel without this layer's share. a_strength: the layer's strength in those rays (0: they did
	/// not take its coverage). An opaque share (transmittance 0) leaves nothing to divide: the answer stays.
	float WithoutOwnLayer(float a_visibility, int3 a_pixel, float a_strength)
	{
		float visibility = a_visibility;
		[branch] if (a_strength > 0.0 && SurfIdOfCharacter(LayerSurface.Load(a_pixel), g_layer & kLayerKeyMask))
		{
			const float t = 1.0 - a_strength * g_layerAlpha;
			visibility = t > 0.0 ? min(a_visibility / t, 1.0) : a_visibility;
		}
		return visibility;
	}
	/// A lamp's answer (a_source: its source + 1). The rays toward a lamp the wearer carries skip the wearer's hand and held item (a lamp held in the
	/// hand) or all of the wearer within the carrier clearance of the lamp (any other): Visibility.hlsli VisCarrierSkip; a layer they skipped has no share.
	/// A source below full strength (fading, the distance band) leaves 1 - S of its light unshadowed (TracePointLightsCS SourceStrength): only the
	/// rest is the rays'. (Where a blocker near the lamp kept its full shadow this takes off less than the share, never more.)
	float LampWithoutOwnLayer(float a_visibility, uint a_source, int3 a_pixel)
	{
		float visibility = a_visibility;
		[branch] if (g_layer != 0u)
		{
			const uint4 frame = LayerTable[0];
			const uint4 lamp = LayerTable[a_source];
			const bool carrier = ((lamp.w ^ g_layer) & kLayerKeyMask) == 0u;
			const bool skipped = carrier && ((lamp.w & kLayerHeld) != 0u ? (g_layer & kLayerCarried) != 0u : distance(asfloat(lamp.xyz), g_layerPosition) <= asfloat(frame.z));
			const float strength = 1.0 - float(lamp.w >> 24u) / 255.0;
			const float traced = strength > 0.0 ? 1.0 - (1.0 - a_visibility) / strength : 0.0;
			[branch] if (!skipped && traced > 0.0)
			{
				visibility = 1.0 - strength * (1.0 - WithoutOwnLayer(traced, a_pixel, asfloat(frame.y)));
			}
		}
		return visibility;
	}
	/// The sun's screen mask at pixel a_pixel (a_mask: as sampled). CombineCS wrote lerp(E, min(E, rt), w) -- E the engine's own mask -- and its parts
	/// beside it (LightLimitFix::A1SunFallback): the same with rt without the layer's share. Only while Ray Tracing wrote this frame's mask.
	float SunWithoutOwnLayer(float a_mask, int3 a_pixel)
	{
		float mask = a_mask;
		[branch] if ((g_layer & kLayerSun) != 0u)
		{
			const float4 parts = LightLimitFix::A1SunFallback.Load(a_pixel);
			const float rt = WithoutOwnLayer(parts.z, a_pixel, asfloat(LayerTable[0].x));
			mask = rt != parts.z ? lerp(parts.y, min(parts.y, rt), parts.w) : a_mask;
		}
		return mask;
	}
#endif

	/// The visibility of source a_source at this pixel, if the pixel traced it (slots 0 - 3, 4 - 5, or the remainder ratio).
	bool SlotVisibility(uint a_source, uint a_tag, int3 a_pixel, uint4 a_ids, float4 a_visibility, out float o_visibility)
	{
		o_visibility = 1.0;
		const bool4 match = a_ids == a_source.xxxx;
		bool traced = any(match);
		float other = 1.0;
		[branch] if (!traced && (a_tag & kWide))
		{
			const float4 wide = WideSlots.Load(a_pixel);
			const uint2 wideIds = uint2(wide.xy * 255.0 + 0.5) & kSourceMask;
			traced = wideIds.x == a_source || wideIds.y == a_source;
			other = wideIds.x == a_source ? wide.z : wide.w;
		}
		// (50n) Not in the slots: the remainder ratio, where this pixel had a remainder sample.
		[branch] if (!traced && (a_tag & kRemainder) && !(a_tag & kNative))
		{
			const float2 rem = RemainderVisibility.Load(a_pixel).xy;
			traced = rem.y > (15.5 / 255.0);  // byte >= 16: a remainder sample here (the low 4 bits: its history length)
			other = rem.x;
		}
		o_visibility = match.x ? a_visibility.x : (match.y ? a_visibility.y : (match.z ? a_visibility.z : (match.w ? a_visibility.w : other)));
#if defined(RT_OWN_LAYER)
		o_visibility = LampWithoutOwnLayer(o_visibility, a_source, a_pixel);  // (contract S3)
#endif
		return traced;
	}

	/// (53w) The light's visibility at a pixel whose slots are loaded (a_ids / a_visibility): its source, the second source (Give to Nearby
	/// Fires) and the window fill strength -- the 53p - 53v "same surface" branch of GetEx, moved here unchanged so the nearby taps share it.
	bool TagVisibility(uint a_tag, int3 a_pixel, uint4 a_ids, float4 a_visibility, out float o_visibility)
	{
		const uint source = a_tag & kSourceMask;
		const uint second = (a_tag >> kSecondShift) & kSourceMask;
		const uint code = TagCode(a_tag);
		float v1, v2;
		const bool t1 = SlotVisibility(source, a_tag, a_pixel, a_ids, a_visibility, v1);
		bool t2 = false;
		v2 = 1.0;
		[branch] if (second != 0u)
			t2 = SlotVisibility(second, a_tag, a_pixel, a_ids, a_visibility, v2);
		const float w2 = second != 0u ? float(code + 1u) / 16.0 : 0.0;
		o_visibility = (t1 && t2) ? lerp(v1, v2, w2) : (t1 ? v1 : v2);
		// Window Fill Shadow Strength.
		[branch] if (second == 0u && code != 0u)
			o_visibility = 1.0 - (1.0 - o_visibility) * (1.0 - float(code) / 7.0);
		return t1 || t2;
	}

	// (53w) "Hair and Eyes: Shadow of the Surface Just Behind" (kStrictFlagNearby, with Own RT Shadow Only; lights WITHOUT an engine shadow map
	// only: an engine shadow-map light keeps its mask channel, as in 53v). A fragment that is not the depth-buffer surface (hair cards, eyes,
	// glass) has no traced visibility of its own. Instead of none (53v: the light shone through the bear-head arch onto eyes and hair), it takes
	// the traced visibility of the depth-buffer surfaces right around and behind it: five taps, its own pixel and four at +-r (camera x / y at
	// the fragment, r = clamp(gap, kNearbyRadiusMin, kNearbyRadiusMax), gap = how far the surface behind lies behind it). A tap counts by how
	// close its surface lies behind the fragment (full within kNearbyFull units, none past kNearbyNone; a surface up to kNearbyFront in front
	// counts as touching) and only where the trace has this light there. Of the best-matching taps (weight >= 0.5 when any has it) the MOST
	// LIT is taken (a hair card's own shadow on the skin under it is a thin stripe pattern: one lit neighbour is enough), so the head's shadow
	// band on back hair (53o: the back's shadow copied 1 - 6 units in front of it) does not come back, while under a large caster (the arch)
	// every tap is dark. Result lerp(1, best, weight): no tap = no answer (53v). Precedent: nearest-depth upsampling (choosing low-resolution
	// samples by depth match, NVIDIA off-screen particles / opacity mapping), and a screen-space shadow buffer read only where the depth
	// matches (UE contact shadows); the "most lit" pick is ours (harness H53w: against rays from the fragment itself).
	static const float kNearbyFull = 4.0;
	static const float kNearbyNone = 12.0;
	static const float kNearbyRadiusMin = 1.5;
	static const float kNearbyRadiusMax = 6.0;
	static const float kNearbyFront = 1.0;

	bool Nearby(uint a_tag, float3 a_viewPosition, float a_ownDepth, float a_gap, uint a_eyeIndex, out float o_visibility)
	{
		const float r = clamp(a_gap, kNearbyRadiusMin, kNearbyRadiusMax);
		float weight = 0.0;
		float bestHi = 0.0;  // the most lit tap of weight >= 0.5
		float bestLo = 0.0;  // ... of any weight
		[loop] for (uint t = 0u; t < 5u; ++t)
		{
			const float2 offset = t == 0u ? float2(0.0, 0.0) : (t == 1u ? float2(r, 0.0) : (t == 2u ? float2(-r, 0.0) : (t == 3u ? float2(0.0, r) : float2(0.0, -r))));
			const float2 uv = FrameBuffer::ViewToUV(a_viewPosition + float3(offset, 0.0), true, a_eyeIndex);
			[branch] if (all(uv > 0.0) && all(uv < 1.0))
			{
				const float behind = SharedData::GetScreenDepth(uv, a_eyeIndex) - a_ownDepth;
				[branch] if (behind >= -kNearbyFront && behind < kNearbyNone)
				{
					const int3 tapPixel = SharedData::ConvertUVToSampleCoord(uv, a_eyeIndex);
					const uint4 tapIds = uint4(Sources.Load(tapPixel) * 255.0 + 0.5) & kSourceMask;
					float tapVisibility;
					[branch] if (TagVisibility(a_tag, tapPixel, tapIds, Visibility.Load(tapPixel), tapVisibility))
					{
						const float w = 1.0 - smoothstep(kNearbyFull, kNearbyNone, max(behind, 0.0));
						weight = max(weight, w);
						bestLo = max(bestLo, tapVisibility);
						if (w >= 0.5)
							bestHi = max(bestHi, tapVisibility);
					}
				}
			}
		}
		o_visibility = lerp(1.0, weight >= 0.5 ? bestHi : bestLo, weight);
		return weight > 0.0;
	}

	/// True when this pixel has a ray-traced visibility for the light with this tag (o_visibility, 0..1).
	/// a_position: SV_Position.xy (render-target pixel); a_screenUV: the shader's screen UV; a_viewPosition: the fragment's view-space position
	/// ((53w) was its depth only); (53p) a_fragmentZ: SV_Position.z; a_own: Own RT Shadow Only is on (used only where kPrepassSurface is false);
	/// (53w) a_nearby: the nearby rule above (only with a_own, where kPrepassSurface is false; off = 53v).
	bool GetEx(uint a_tag, float2 a_position, float2 a_screenUV, float3 a_viewPosition, float a_fragmentZ, uint a_eyeIndex, bool a_own, bool a_nearby, out float o_visibility)
	{
		// One exit (fxc warns about early returns from a function called inside a condition).
		o_visibility = 1.0;
		bool found = false;
		const uint source = a_tag & kSourceMask;
		[branch] if (source != 0u && !((a_tag & kSplit) && a_screenUV.x >= 0.5))
		{
			const int3 pixel = int3(int2(a_position), 0);
			// The traced surface is the one in the depth buffer.
			const float sceneDepth = SharedData::GetScreenDepth(a_screenUV, a_eyeIndex);
			bool here;
			float fragmentDepth = a_viewPosition.z;
			[branch] if (a_own && !kPrepassSurface)
			{
				fragmentDepth = SharedData::GetScreenDepth(a_fragmentZ);
				here = HR_AcceptAt(sceneDepth - fragmentDepth, fragmentDepth, 0.0, kHROwnSurface);  // (stage C) the one test
			}
			else
			{
				here = HR_AcceptAt(sceneDepth - a_viewPosition.z, a_viewPosition.z, 0.0, kHRNear);  // (stage C) the one test
			}
			[branch] if (here)
			{
				const uint4 ids = uint4(Sources.Load(pixel) * 255.0 + 0.5) & kSourceMask;
				found = TagVisibility(a_tag, pixel, ids, Visibility.Load(pixel), o_visibility);
			}
			else if (a_nearby && a_own && !kPrepassSurface && !(a_tag & kNative))
			{
				found = Nearby(a_tag, a_viewPosition, fragmentDepth, sceneDepth - fragmentDepth, a_eyeIndex, o_visibility);
			}
		}
		return found;
	}

	/// (53aj) Lighting's entry: the hair card's own rays first (HairEntry), else GetEx with the strict flags' Own RT Shadow Only / Nearby bits.
	/// Without kStrictFlagHairOwn (the switch off, no hair pass this frame) exactly GetEx.
	bool GetEx2(uint a_tag, uint a_strict, float2 a_position, float2 a_screenUV, float3 a_viewPosition, float a_fragmentZ, uint a_eyeIndex, out float o_visibility)
	{
		o_visibility = 1.0;
		bool found = false;
		bool hair = false;
		const uint source = a_tag & kSourceMask;
		uint bits;
		[branch] if (source != 0u && !((a_tag & kSplit) && a_screenUV.x >= 0.5) && HairEntry(a_strict, a_position, a_viewPosition, bits))
		{
			const int3 pixel = int3(int2(a_position), 0);
			const uint4 ids = uint4(Sources.Load(pixel) * 255.0 + 0.5) & kSourceMask;
			hair = HairTagVisibility(a_tag, ids, bits, o_visibility);
			found = hair;
		}
		[branch] if (!hair)
			found = GetEx(a_tag, a_position, a_screenUV, a_viewPosition, a_fragmentZ, a_eyeIndex, (a_strict & kStrictFlagOwnRtOnly) != 0u, (a_strict & kStrictFlagNearby) != 0u, o_visibility);
		return found;
	}

	/// The 53o entry (Water, the other callers): the 2 % + 4-unit depth rule.
	bool Get(uint a_tag, float2 a_position, float2 a_screenUV, float a_viewDepth, uint a_eyeIndex, out float o_visibility)
	{
		return GetEx(a_tag, a_position, a_screenUV, float3(0.0, 0.0, a_viewDepth), 0.0, a_eyeIndex, false, false, o_visibility);
	}

	// (47h) "Point Light Shadows on Water" (kWaterBed in the tag). Water is drawn after the depth prepass, so Get() never matches it
	// and a traced light shone on the water through walls (the Riverwood forge on the river behind its stone foundation).
	// (47i) The trace traces the pixel's sources from the water surface itself (TracePointLightsCS kFlagWater): last frame's water
	// distance at this pixel (WaterDistance, 0 = none) along this frame's view ray, the visibility per slot in WaterVisibility (same
	// slots as Sources). Used where this water fragment lies at that distance (2 % + 4 units, as Get()): then the traced point is
	// this fragment. Else the old path (47h's river-bed borrowing is gone: it failed at normal view angles).
	static const uint kWaterBed = 1u << 12;
	Texture2D<unorm float4> WaterVisibility : register(t42);
	Texture2D<float> WaterDistance : register(t43);

	/// a_viewPosition: the water fragment's view-space position; a_lightDistance: from the fragment to the light (units, unused).
	bool GetWater(uint a_tag, float2 a_position, float2 a_screenUV, float3 a_viewPosition, float a_lightDistance, uint a_eyeIndex, out float o_visibility)
	{
		o_visibility = 1.0;
		bool found = false;
		const uint source = a_tag & kSourceMask;
		[branch] if (source != 0u && (a_tag & kWaterBed) && !((a_tag & kSplit) && a_screenUV.x >= 0.5))
		{
			const int3 pixel = int3(int2(a_position), 0);
			const uint4 ids = uint4(Sources.Load(pixel) * 255.0 + 0.5) & kSourceMask;
			const uint second = (a_tag >> kSecondShift) & kSourceMask;  // (53p) Give to Nearby Fires
			const bool4 match = ids == source.xxxx;
			const bool4 match2 = second != 0u ? ids == second.xxxx : bool4(false, false, false, false);
			[branch] if (any(match) || any(match2))
			{
				const float traced = WaterDistance.Load(pixel);
				const float distance = length(a_viewPosition);
				[branch] if (traced > 0.0 && HR_AcceptAt(traced - distance, distance, 0.0, kHRNear))  // (stage C) the one test
				{
					const float4 visibility = WaterVisibility.Load(pixel);
					const float v1 = match.x ? visibility.x : (match.y ? visibility.y : (match.z ? visibility.z : visibility.w));
					const float v2 = match2.x ? visibility.x : (match2.y ? visibility.y : (match2.z ? visibility.z : visibility.w));
					const float w2 = float(TagCode(a_tag) + 1u) / 16.0;
					o_visibility = (any(match) && any(match2)) ? lerp(v1, v2, w2) : (any(match) ? v1 : v2);
					// (53p) Window Fill Shadow Strength on water too.
					[branch] if (second == 0u && TagCode(a_tag) != 0u)
						o_visibility = 1.0 - (1.0 - o_visibility) * (1.0 - float(TagCode(a_tag)) / 7.0);
					found = true;
				}
			}
		}
		return found;
	}
}

#endif  // RT_POINT_LIGHT_SHADOWS_HLSLI
