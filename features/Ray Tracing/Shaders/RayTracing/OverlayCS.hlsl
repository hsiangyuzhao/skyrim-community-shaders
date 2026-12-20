// (45) Ray Tracing (prototype): blends the debug view colours over the lit scene (after the
// deferred composite, before transparency and post-processing).

#include "RayTracing/Common.hlsli"

Texture2D<unorm float4> DebugColor : register(t0);
RWTexture2D<float4> Scene : register(u0);
#if defined(REFLECTION_OWNER)
#	include "Common/ReflectionOwner.hlsli"
// (53p) "Reflection Owner": t0 = the SSRT specular march's owner mix (its own size; alpha 1 = written this frame), t1 = REFLECTANCE
// (DeferredCompositeCS's reflection weight: Fresnel x strength), t2 = the depth copy (sky = no owner). Size.z = Dynamic Cubemaps loaded.
Texture2D<float4> OwnerReflectance : register(t1);
Texture2D<float> OwnerDepth : register(t2);
#endif

#if defined(CHAR_DEBUG)
// (53z) Ray-tracing occluder diagnostics, drawn after the forward pass (RayTracing::DrawLateCharacterOverlay): t1 = the debug variants'
// per-pixel record (Shaders/DebugTools.hlsli DbgPixel), t2 = the final depth (hair included). b1 = its own constants (b0 is not bound).
Texture2D<uint2> DbgPixel : register(t1);
Texture2D<float> DbgDepth : register(t2);
cbuffer CharDebugCB : register(b1)
{
	row_major float4x4 DbgInvViewProj;  // the trace's (camera-relative)
	float4 DbgSpheres[2];               // the characters' bounds (camera-relative xyz, radius; 0 = none)
	uint4 DbgSize;                      // render width, height, view (1 Shadow Blockers, 2 RT Geometry, (54e) 3 Deciding Family, 0 crosshair only), flags (1 crosshair)
	uint4 DbgParams;                    // class filter (RT Geometry), unused
};

// (54e) S0.4 provenance: "Deciding Family" reads the same Shadow Blockers record and maps it with the table the offline tools use.
#	include "RayTracing/DecidingFamily.hlsli"

// One colour per family (the menu's legend line; spec-s04 §8).
float3 DbgFamilyColour(uint f)
{
	switch (f) {
	case 1u: return float3(1.0, 1.0, 1.0);    // R1 ray origin: white
	case 2u: return float3(1.0, 0.35, 0.75);  // R2 character table: pink
	case 3u: return float3(1.0, 0.95, 0.15);  // R3 hair: yellow
	case 4u: return float3(0.2, 0.45, 1.0);   // R4 equipment / sheer: blue
	case 5u: return float3(1.0, 0.5, 0.0);    // R5 fixture parts: orange
	case 6u: return float3(0.12, 0.12, 0.12); // R6 selection (no traced light): near black
	case 7u: return float3(0.2, 0.85, 0.25);  // R7 foliage / world alpha: green
	case 8u: return float3(0.0, 0.9, 0.9);    // R8 water (offline only)
	case 9u: return float3(0.55, 0.55, 0.55); // world (static opaque): grey
	default: return float3(1.0, 0.0, 0.0);    // unattributed: red
	}
}

// One colour per part class (RayProbe.h PartClass; the menu tooltip's legend).
float3 DbgClassColour(uint c)
{
	switch (c) {
	case 1u: return float3(1.0, 0.45, 0.7);   // body skin: pink
	case 2u: return float3(1.0, 0.55, 0.1);   // head / face: orange
	case 3u: return float3(1.0, 0.95, 0.15);  // hair: yellow
	case 4u: return float3(1.0, 1.0, 1.0);    // eyes: white
	case 5u: return float3(0.55, 0.3, 0.1);   // brows / lashes / facial hair: brown
	case 6u: return float3(1.0, 0.8, 0.6);    // hands: peach
	case 7u: return float3(0.2, 0.45, 1.0);   // clothing / armour: blue
	case 8u: return float3(0.7, 0.3, 1.0);    // physics part: purple
	case 9u: return float3(1.0, 0.1, 0.1);    // another actor: red
	case 10u: return float3(0.6, 0.6, 0.6);   // static world: grey
	case 11u: return float3(0.2, 0.85, 0.25); // tree / foliage: green
	case 12u: return float3(0.0, 0.0, 0.0);   // blocked by a rule without a ray: black
	case 14u: return float3(0.0, 0.0, 0.0);   // (54e) coverage transmittance (was class 12): black as before
	case 15u: return float3(0.0, 0.0, 0.0);   // (54e) shading offset (was class 12): black as before
	default: return float3(0.4, 0.9, 0.9);    // unknown: pale cyan
	}
}

// One colour per release rule (RayProbe.h ReleaseRule).
float3 DbgRuleColour(uint r)
{
	switch (r) {
	case 1u: return float3(0.0, 1.0, 1.0);   // inside hit: cyan
	case 2u: return float3(1.0, 0.0, 1.0);   // primitive exclusion: magenta
	case 3u: return float3(1.0, 1.0, 0.0);   // alpha / faint strand: yellow
	case 4u: return float3(0.0, 1.0, 0.0);   // left to the smooth start: green
	case 5u: return float3(1.0, 1.0, 1.0);   // nearer than the ray start: white
	case 6u: return float3(1.0, 0.5, 0.0);   // the light's carrier: orange
	case 7u: return float3(0.2, 0.4, 1.0);   // own-body facing rule: blue
	case 8u: return float3(0.55, 0.0, 1.0);  // (53ac) below the smooth surface, own body not tested: violet
	case 10u: return float3(0.0, 0.55, 0.55); // (53ac) the receiving triangle met from inside: teal
	case 11u: return float3(0.6, 1.0, 0.6);   // (53ai) the same stretch of skin within the facet scale: light green
	case 12u: return float3(0.8, 0.6, 1.0);  // (54p item 5) the own skin shape within the normal-map release distance: lavender
	default: return float3(1.0, 0.0, 0.0);   // other: red
	}
}

float3 DbgPositionAt(uint2 p, float depth)
{
	const float2 uv = (float2(p) + 0.5) / float2(DbgSize.xy);
	const float4 clip = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0);
	const float4 pos = mul(DbgInvViewProj, clip);
	return pos.xyz / pos.w;
}

bool DbgInCharacter(float3 P)
{
	[unroll] for (uint i = 0u; i < 2u; ++i)
	{
		const float3 d = P - DbgSpheres[i].xyz;
		if (DbgSpheres[i].w > 0.0 && dot(d, d) <= DbgSpheres[i].w * DbgSpheres[i].w)
			return true;
	}
	return false;
}

// RT Geometry: this pixel's record (written, character hit, its triangle hash).
bool DbgGeomHit(uint2 p, out uint o_hash)
{
	o_hash = 0u;
	if (any(p >= DbgSize.xy))
		return false;
	const uint x = DbgPixel[p].x;
	o_hash = (x >> 8u) & 0x7Fu;
	return (x & 0xA0u) == 0xA0u;
}
#endif

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
#if defined(CHAR_DEBUG)
	if (any(dtid.xy >= DbgSize.xy))
		return;
	float4 color = Scene[dtid.xy];
	const uint2 p = dtid.xy;
	if (DbgSize.z == 1u) {
		// Shadow Blockers: x = written | state << 16 | slot << 13 | partial << 12 | distance << 4 | class, y = rule | released class << 4 |
		// released distance << 8 | shadow << 16 (DebugTools.hlsli DbgPixelRecord).
		const uint2 rec = DbgPixel[p];
		if ((rec.x & 0x80000000u) != 0u) {
			const uint state = (rec.x >> 16u) & 3u;
			if (state == 2u) {
				const float dist = float((rec.x >> 4u) & 0xFFu) / 255.0;
				const bool partial = ((rec.x >> 12u) & 1u) != 0u;
				const float3 c = DbgClassColour(rec.x & 0xFu) * lerp(1.0, 0.3, dist);
				color.rgb = lerp(color.rgb, c, partial ? 0.45 : 0.85);
			} else if (state == 3u && (p.x & 3u) == 0u && (p.y & 3u) == 0u) {
				color.rgb = lerp(color.rgb, float3(0.15, 0.15, 0.15), 0.8);
			}
			const uint rule = rec.y & 0xFu;
			if (rule != 0u && ((p.x + p.y) / 3u) % 4u == 0u) {
				const float relDist = float((rec.y >> 8u) & 0xFFu) / 255.0;
				color.rgb = DbgRuleColour(rule) * lerp(1.0, 0.45, relDist);
			}
		}
	} else if (DbgSize.z == 3u) {
		// (54e) Deciding Family: the record's family (DecidingFamily.hlsli). Receiver on a character = the final depth's position inside a
		// character's bound sphere (the record does not hold the receiver). No colour = lit with nothing met (or no record).
		const uint2 rec = DbgPixel[p];
		const float depth = DbgDepth[p];
		const bool onChar = depth < 0.99999 && DbgInCharacter(DbgPositionAt(p, depth));
		const uint family = DecidingFamily(rec.x, rec.y, onChar);
		if (family != kDfNone)
			color.rgb = lerp(color.rgb, DbgFamilyColour(family), ((rec.x >> 16u) & 3u) == 1u ? 0.55 : 0.8);  // lit (a released rule): lighter
	} else if (DbgSize.z == 4u) {
		// (U1-2) Receiver Match: the receiving surface's entry per pixel (DebugTools.hlsli kDbgViewReceiver): x bit 9 asked, bits 4 - 6 why (0 one
		// surface, 1 world, 2 a marked pixel missed, 3 more than one, 4 an older pose without a bound, 5 = 1 or 2 with a drawn surface met),
		// bits 7 - 8 the marks, bit 10 found along the depth normal, bit 13 an older pose accepted by its bound. No colour: a world surface.
		const uint2 rec = DbgPixel[p];
		if ((rec.x & 0x200u) != 0u) {
			const uint why = (rec.x >> 4u) & 7u;
			const bool marked = ((rec.x >> 7u) & 3u) != 0u;
			if (why == 0u)
				color.rgb = lerp(color.rgb, (rec.x & 0x2000u) != 0u ? float3(0.2, 0.4, 1.0) : ((rec.x & 0x400u) != 0u ? float3(0.0, 0.9, 0.9) : float3(0.3, 1.0, 0.3)), 0.3);
			else if (why == 2u || (why == 5u && marked))
				color.rgb = lerp(color.rgb, float3(1.0, 0.0, 0.0), 0.85);
			else if (why == 3u)
				color.rgb = lerp(color.rgb, float3(1.0, 0.9, 0.0), 0.85);
			else if (why == 4u)
				color.rgb = lerp(color.rgb, float3(1.0, 0.0, 1.0), 0.85);
		}
	} else if (DbgSize.z == 2u) {
		// RT Geometry: x = class | front << 4 | character hit << 5 | scene hit << 6 | written << 7 | triangle hash << 8 | half(scene t) << 16,
		// y = the character hit's distance (DbgSunGeometry); compared here with the final depth.
		const uint2 rec = DbgPixel[p];
		if ((rec.x & 0x80u) != 0u) {
			const float depth = DbgDepth[p];
			const bool sky = depth >= 0.99999;
			const float3 P = DbgPositionAt(p, depth);
			const float dRaster = sky ? 1.0e30 : length(P);
			const float tol = max(4.0, 0.02 * (sky ? 0.0 : dRaster));
			const bool charHit = (rec.x & 0x20u) != 0u;
			const bool sceneHit = (rec.x & 0x40u) != 0u;
			const float tc = asfloat(rec.y);
			const float ts = f16tof32(rec.x >> 16u);
			const bool sceneMatch = sceneHit && !sky && abs(ts - dRaster) <= tol;
			const bool filtered = DbgParams.x != 0u;
			if (charHit && tc < dRaster - tol) {
				// The ray-traced surface is in front of what is drawn: the occluder is fatter than the model.
				color.rgb = lerp(color.rgb, float3(1.0, 0.45, 0.0), 0.8);
			} else if (charHit && abs(tc - dRaster) <= tol) {
				color.rgb = lerp(color.rgb, DbgClassColour(rec.x & 0xFu), 0.6);
				// Silhouette (a neighbour without a character hit): green = matches the picture.
				uint h;
				const bool l = DbgGeomHit(uint2(p.x - 1u, p.y), h), r = DbgGeomHit(uint2(p.x + 1u, p.y), h), u = DbgGeomHit(uint2(p.x, p.y - 1u), h),
						   d = DbgGeomHit(uint2(p.x, p.y + 1u), h);
				if (!(l && r && u && d))
					color.rgb = float3(0.1, 1.0, 0.1);
			} else if (!filtered && !sky && DbgInCharacter(P) && !sceneMatch) {
				// A character pixel on screen with no ray-traced surface there (missing from the ray-traced scene).
				color.rgb = lerp(color.rgb, float3(1.0, 0.0, 1.0), 0.75);
			}
			// Triangle edges: the triangle hash changes towards the right / lower neighbour.
			if (charHit && tc <= dRaster + tol) {
				uint hr, hd;
				const uint hs = (rec.x >> 8u) & 0x7Fu;
				const bool er = DbgGeomHit(uint2(p.x + 1u, p.y), hr) && hr != hs;
				const bool ed = DbgGeomHit(uint2(p.x, p.y + 1u), hd) && hd != hs;
				if (er || ed)
					color.rgb *= 0.25;
			}
		}
	}
	// The Ray Probe's crosshair at the screen centre (the probed pixel): white with a dark outline.
	if ((DbgSize.w & 1u) != 0u) {
		const int2 c = int2(DbgSize.xy / 2u);
		const int2 o = int2(p) - c;
		const bool arm = (abs(o.x) <= 10 && abs(o.y) <= 1) || (abs(o.y) <= 10 && abs(o.x) <= 1);
		const bool core = (abs(o.x) <= 9 && o.y == 0) || (abs(o.y) <= 9 && o.x == 0);
		if (arm && !(abs(o.x) <= 2 && abs(o.y) <= 2))
			color.rgb = core ? float3(1.0, 1.0, 1.0) : float3(0.0, 0.0, 0.0);
	}
	Scene[dtid.xy] = color;
#else
	if (any(dtid.xy >= Size.xy))
		return;
#if defined(REFLECTION_OWNER)
	// Every surface pixel, opaque: the owner colour x the brightness of its reflection weight; grey = no reflectance (too rough / none).
	if (OwnerDepth[dtid.xy] >= 0.99999)
		return;
	const float3 r = OwnerReflectance[dtid.xy].rgb;
	const float w = max(r.r, max(r.g, r.b));
	float3 owner = ReflectionOwner::kNone;
	[branch] if (w > 0.0)
	{
		uint ow, oh;
		DebugColor.GetDimensions(ow, oh);
		float4 o = 0.0;
		[branch] if (ow > 0u && oh > 0u)
			o = DebugColor[min(uint2(float2(dtid.xy) * float2(ow, oh) / float2(Size.xy)), uint2(ow, oh) - 1u)];
		owner = (o.a > 0.5 ? o.rgb : (Size.z != 0u ? ReflectionOwner::kCube : ReflectionOwner::kEngineSky)) * ReflectionOwner::Brightness(w);
	}
	float4 sceneColor = Scene[dtid.xy];
	sceneColor.rgb = owner;
	Scene[dtid.xy] = sceneColor;
#else
#if defined(CHAR_VS_SCREEN)
	// (53p) "Characters: RT vs Screen": t0 is the trace's visibility texture; .y the character class (TraceShadowsCS kFlagCharDebug):
	// 1 green match, 0.6 orange RT in front, 0.4 blue RT behind, 0.2 magenta nothing ray-traced, 0 nothing drawn.
	const float cls = DebugColor[dtid.xy].y;
	float4 debug = 0.0;
	if (cls > 0.9)
		debug = float4(0.1, 1.0, 0.1, 0.7);
	else if (cls > 0.5)
		debug = float4(1.0, 0.5, 0.0, 0.85);
	else if (cls > 0.3)
		debug = float4(0.1, 0.35, 1.0, 0.85);
	else if (cls > 0.1)
		debug = float4(1.0, 0.0, 1.0, 0.85);
#else
	const float4 debug = DebugColor[dtid.xy];
#endif
	if (debug.a <= 0.0)
		return;
	float4 color = Scene[dtid.xy];
	// (45g) A light tint (about 25-40 % at most, slightly desaturated) so the geometry underneath
	// stays readable in screenshots; the views' own opacities keep their relative weight.
	// Opaque entries (Raw RT Visibility) still replace the scene.
	if (debug.a >= 0.999) {
		color.rgb = debug.rgb * 0.6;
	} else {
		const float3 tint = lerp(dot(debug.rgb, float3(0.3333, 0.3333, 0.3333)).xxx, debug.rgb, 0.8) * 0.6;
		color.rgb = lerp(color.rgb, tint, saturate(debug.a * 0.6));
	}
	Scene[dtid.xy] = color;
#endif  // REFLECTION_OWNER
#endif  // CHAR_DEBUG
}
