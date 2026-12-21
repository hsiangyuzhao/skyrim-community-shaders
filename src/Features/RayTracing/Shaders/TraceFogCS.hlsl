// (49b) RT fog visibility, inline RayQuery (DXR 1.1), cs_6_5. Compiled at build time like TraceShadowsCS (CMakeLists.txt) and
// run on Ray Tracing's own D3D12 queue in its own list, after the reflection list (a fourth fence). The volumetric fog reads the
// result one frame later (reprojected with its own history matrices, VolumetricFogRTVisibilityCS), so no D3D11 pass waits for it in
// the frame it is traced.
//
// The froxel lattice is the near grid of Exponential Height Fog's volumetric fog (VolumetricFogCSCommon.hlsli): Grid.xyz cells, the
// grid uv spanning the render, slice depths from ZParams (VolumetricSliceToDepth), device depth from the camera's clip constants.
// Positions are camera-relative (the TLAS is built around the same camera position).
//
// Sun (default): per froxel one any-hit ray toward the sun from a jittered point inside the cell (a new point every frame; the fog's
// history averages them). Froxels behind the opaque surface of their tile (the farthest depth of five samples in the tile) are
// skipped. Output u0 (R8G8B8A8_UNORM, shared with D3D11), a 2D atlas: texel (x, y + Grid.y * (z / 2)), rg = slice z even, ba = slice z
// odd; r / b = visibility (1 lit, 0 blocked), g / a = how much to trust it (the hand-off band to the edge of the traced area x the RT
// fade-in; 0 = no data: behind the surface, outside the traced area). Alpha-tested casters (RT_ALPHA): at most kAlphaCandidateBudget
// candidates per ray, beyond that the ray counts as blocked (leaf canopies stay bounded).
//
// FOG_LIGHTS: half resolution in x / y (each texel is a 2x2 block of froxels), full z. Per texel the four point-light sources (the RT
// point-light shadow sources, RayTracing/PointLights.h; window beams included) that light its centre most (attenuation x intensity
// x spot cone, no facing term) get one short occlusion ray each (scene instances only, characters not tested). Output u1
// (R8G8B8A8_UNORM): visibility per slot k; u2 (R8G8B8A8_UNORM): source slot + 1 per k (byte; 0 = empty). Atlas texel
// (x, y + ceil(Grid.y / 2) * z).

struct FogConstants
{
	row_major float4x4 InvViewProj;  // FrameBuffer::CameraViewProjInverse (jittered, as the depth)
	float4 ToSun;                    // xyz to the sun (world axes), w max ray length
	uint4 Grid;                      // full-resolution near grid x, y, z; w flags
	float4 ZParams;                  // slice distribution: scale, offset, distribution; w the RT fade (0..1)
	float4 Camera;                   // SharedData::CameraData x, z, w (device depth from view depth); w frame index
	float4 Rect;                     // camera-relative xy min / max of the traced area
	float4 Lights;                   // x sources to scan, y hand-off band (units), z ray start offset, w beam exit margin
	float4 Bounds;                   // x / y camera-relative z min / max of the interior (beams), z / w unused
	float4 RenderSize;               // xy render size, zw 1 / size
};

ConstantBuffer<FogConstants> C : register(b0);
RaytracingAccelerationStructure Scene : register(t0);
Texture2D<float> DepthMask : register(t5);  // |value| = the game's depth after the depth prepass (PrepareCS)
RWTexture2D<unorm float4> FogSun : register(u0);
RWTexture2D<unorm float4> FogLightVis : register(u1);
RWTexture2D<unorm float4> FogLightId : register(u2);

static const uint kFlagInterior = 1u;  // the beams' rays end where they leave the interior box (Rect xy, Bounds xy as z)
static const uint kSlicesPerThread = 8u;
static const uint kFlagRayStart = 2u;   // (R1) a point in air needs no offset: the rays start at the froxel's point
static const uint kFlagCharTable = 4u;  // (R2) characters shadow the lights in the fog (a light someone carries: the scene only, its hand would hide it)
// (R8, spec-r6-r8 4.2.5) FOG_LIGHTS: the three strongest lights get a ray each; slot 3 holds the ratio of all the other lights of the texel (Heitz, Hill,
// McGuire, I3D 2018: shadowed = unshadowed x ratio), estimated by one ray to one of them picked in proportion to its rank (weighted reservoir sampling,
// Chao 1982; as ReSTIR, Bitterli et al. 2020). Its id is kRestId; a light found in no slot reads it (RTFogVisibility.hlsli). The fog's own temporal
// filter (VolumetricFogRTVisibilityCS, same id) and the scattering pass average the one-sample estimate. Off (old arm): the four strongest, as before.
static const uint kFlagRest = 8u;
static const uint kRestId = 127u;
#include "RayLibConstants.hlsli"  // (A2 r9) the shared kernel constants: one definition each
static const uint kSunMask = 0xF7u;    // every instance but terrain (TraceShadowsCS RT_SCENE_MASK)

#if defined(FOG_LIGHTS)
struct PLSource
{
	float4 PosRadius;  // camera-relative position, radius
	float4 Atten;      // inverse radius, ISL fade zone, ISL size bias, intensity
	float4 Spot;       // spot: direction (light to surface), tan of the larger half width; aim target; room box (half floats)
	uint4 Info;        // flags, clearance (float bits), spot falloff exponent (float bits), carrier key
};
StructuredBuffer<PLSource> Sources : register(t1);
// (R8 telemetry) Counters of the new rules, never cleared (the Backend reads the difference between two read-backs; Backend.h kFogCount*): one atomic
// per wave. 0 fog cells with a light, 1 of them with the rest ratio, 2 fog frames counted, 3 water pixels with a light, 4 water lights left
// without a ray (past the four), 5 water pixels with such a light, 6 water frames counted. Only the R8 kernels write it (old arm: unchanged).
RWByteAddressBuffer FogCount : register(u4);
void CountAdd(uint a_word, uint a_value)
{
	const uint sum = WaveActiveSum(a_value);
	if (WaveIsFirstLane() && sum != 0u)
		FogCount.InterlockedAdd(a_word * 4u, sum);
}
#endif

#if defined(FOG_WATER)
// (R8, spec-r6-r8 4.3) This frame's water surface (WaterSurfaceDraw.hlsl, drawn before the D3D11 ready signal): asuint of the camera distance of the
// nearest water in front of the opaque depth; 0xFFFFFFFF = no water. Output per pixel: the four lights that light the water point most (normal up),
// each 7 bits source slot + 1 and 9 bits visibility (V x 511) in one channel; 0 = empty. Read by Water.hlsl (RayTracing/WaterOwnLights.hlsli).
Texture2D<uint> WaterSurface : register(t6);
RWTexture2D<uint4> WaterOwn : register(u3);
#endif

#if defined(RT_ALPHA)
// As TraceShadowsCS RT_ALPHA (same registers and records).
static const uint kAlphaCandidateBudget = 8u;  // per ray; past it the ray counts as blocked (the fog is coarse; bounded cost)

struct AlphaInfo
{
	uint UvBase;
	uint Triangles;
	uint Texture;
	uint Flags;
	float Threshold;
	float AlphaScale;
	float TextureSize;
	float TextureLevels;
	float4 UvTransform;
};

StructuredBuffer<AlphaInfo> AlphaInfos : register(t2);
StructuredBuffer<uint2> AlphaUVs : register(t3);
Texture2DArray<float> AlphaLayers : register(t4);
Texture2D<float4> AlphaTextures[kAlphaTextureSlots] : register(t0, space1);
SamplerState AlphaSampler : register(s0);

// (S1.3 C1) The cut-out test is RayLib's (RayLibAlpha.hlsli), with the fog rule: a 64-texel floor, the copy layers at mip 0.
#define RL_ALPHA_MIN_TEXELS 64.0
// (R3, spec-r3-r5 section 1.5) The dropped hair draw copy and duplicate sheets never block here.
#define RL_ALPHA_SKIP_COPIES
#include "RayLibAlpha.hlsli"
#endif

// (S1.3 C2) Blocked is RayLib's row kFroxel (RayLib.hlsli; generated by RayLibTrace.inl): budget 8, past it solid; the fog's RL_AlphaBlocks
// (64-texel floor); constant footprint; without RT_ALPHA cut-outs solid. kFroxelSun (mask 0xF7) and kFroxelLight (mask 0x01, kBeamCull)
// differ at the call sites.
#include "RayLib.hlsli"
#define RL_ROW kFroxel
#define RL_SIGNATURE bool Blocked(float3 origin, float3 dir, float tMax, uint mask, uint rayFlags, float footprint)
#define RL_ORIGIN origin
#define RL_DIR dir
#define RL_TMIN 0.0
#define RL_TMAX tMax
#define RL_FLAGS rayFlags
#define RL_MASK mask
#define RL_FOOTPRINT footprint
#define RL_EPILOGUE return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
#include "RayLibTrace.inl"

// (S3.1a) The kernel's light-visibility entry (RayLibLight.inl): the froxel rows.
#define RL_LV_FROXEL_SUN
#define RL_LV_FROXEL_LIGHT
#include "RayLibLight.inl"

// (U2) This kernel takes its rays from the ray segment (RayOriginTable.hlsli RaySegmentOf) in its arm (kFlagRayStart and kFlagCharTable on).
#define RO_FOG_SEGMENT
#if defined(FOG_WATER)
#include "RayOrigin.hlsli"  // (R1) RayOriginDepthError: the water rays' start
#else
#include "RayOriginTable.hlsli"  // (A2) the froxel starts' rows (no ray queries)
#endif

uint HashUint(uint x)
{
	x ^= x >> 16;
	x *= 0x7feb352du;
	x ^= x >> 15;
	x *= 0x846ca68bu;
	x ^= x >> 16;
	return x;
}

// Three values in [0, 1) per cell and frame (a new point inside the cell every frame).
float3 CellJitter(uint3 cell, uint frame)
{
	const uint h0 = HashUint(cell.x * 73856093u ^ cell.y * 19349663u ^ cell.z * 83492791u ^ frame * 2654435761u);
	const uint h1 = HashUint(h0 + 0x9E3779B9u);
	return float3(float(h0 & 0xFFFFu), float(h0 >> 16), float(h1 & 0xFFFFu)) / 65536.0;
}

// VolumetricFogCommon.hlsli VolumetricSliceToDepth.
float SliceDepth(float slice)
{
	const float sliceExp = exp2(min(slice / max(C.ZParams.z, 1e-4), 120.0));
	return (sliceExp - C.ZParams.y) / max(C.ZParams.x, 1e-20);
}

float DeviceDepth(float viewDepth)
{
	return (C.Camera.x - C.Camera.z / max(viewDepth, 1e-3)) / C.Camera.y;
}

// Camera-relative position at grid uv and view depth (VolumetricFogCSCommon.hlsli ComputeCellWorldPosition, eye 0).
float3 GridPosition(float2 gridUV, float viewDepth)
{
	const float2 ndc = gridUV * float2(2.0, -2.0) + float2(-1.0, 1.0);
	const float4 pos = mul(C.InvViewProj, float4(ndc, DeviceDepth(viewDepth), 1.0));
	return pos.xyz / pos.w;
}

// The farthest opaque depth (device) of the screen tile [uv0, uv1): four inset corners and the centre. Sky = 1.
float TileFarDepth(float2 uv0, float2 uv1)
{
	const float2 inset = (uv1 - uv0) * 0.1;
	const float2 a = uv0 + inset, b = uv1 - inset, m = (uv0 + uv1) * 0.5;
	const int2 maxP = int2(C.RenderSize.xy) - 1;
	float d = 0.0;
	d = max(d, abs(DepthMask[clamp(int2(a * C.RenderSize.xy), 0, maxP)]));
	d = max(d, abs(DepthMask[clamp(int2(float2(b.x, a.y) * C.RenderSize.xy), 0, maxP)]));
	d = max(d, abs(DepthMask[clamp(int2(float2(a.x, b.y) * C.RenderSize.xy), 0, maxP)]));
	d = max(d, abs(DepthMask[clamp(int2(b * C.RenderSize.xy), 0, maxP)]));
	d = max(d, abs(DepthMask[clamp(int2(m * C.RenderSize.xy), 0, maxP)]));
	return d <= 0.0 ? 1.0 : d;
}

// The trust of a ray-traced result at P: 1 inside the traced area, fading to 0 over the hand-off band at its edge, x the RT fade-in.
float Coverage(float3 P)
{
	const float edge = min(min(P.x - C.Rect.x, C.Rect.z - P.x), min(P.y - C.Rect.y, C.Rect.w - P.y));
	return saturate(edge / max(C.Lights.y, 1.0)) * saturate(C.ZParams.w);
}

#if defined(FOG_LIGHTS)
float Attenuation(PLSource s, float d)
{
	if (d >= s.PosRadius.w)
		return 0.0;
	[branch] if (s.Info.x & kSourceISL)
	{
		const float t = saturate((s.PosRadius.w - d) * s.Atten.y);
		return kScaledUnitsSq / (d * d + s.Atten.z) * t * t * (3.0 - 2.0 * t);
	}
	const float f = d * s.Atten.x;
	return 1.0 - f * f;
}

float SpotFactor(PLSource s, float3 P)
{
	[branch] if (!(s.Info.x & kSourceSpot))
		return 1.0;
	const float3 v = P - s.PosRadius.xyz;
	const float len = length(v);
	const float c = len > 1e-3 ? dot(v / len, s.Spot.xyz) : 0.0;
	if (c <= 1e-4)
		return 0.0;
	const float tanAngle = sqrt(saturate(1.0 - c * c)) / c;
	const float r = tanAngle / max(s.Spot.w, 1e-4);
	if (r >= 1.0)
		return 0.0;
	return saturate(1.0 - pow(max(r, 1e-6), max(asfloat(s.Info.z), 0.01)));
}

// How much a source lights the air at P (TracePointLightsCS Contribution without the facing term; window beams: no fall-off, nothing
// past their radius).
float Rank(PLSource src, float3 P)
{
	[branch] if (src.Info.x & kSourceRoomBox)
	{
		const uint3 b = asuint(src.Spot.xyz);
		const float3 lo = float3(f16tof32(b.x), f16tof32(b.x >> 16), f16tof32(b.y));
		const float3 hi = float3(f16tof32(b.y >> 16), f16tof32(b.z), f16tof32(b.z >> 16));
		if (any(P < lo) || any(P > hi))
			return 0.0;
	}
	const float d = length(src.PosRadius.xyz - P);
	const bool beam = (src.Info.x & kSourceBeam) != 0u;
	if (beam && d >= src.PosRadius.w)
		return 0.0;
	const float atten = beam ? 1.0 : Attenuation(src, d);
	return max(src.Atten.w, 0.0) * atten * SpotFactor(src, P);
}

float ExitDistance(float3 origin, float3 dir)
{
	const float3 lo = float3(C.Rect.x, C.Rect.y, C.Bounds.x);
	const float3 hi = float3(C.Rect.z, C.Rect.w, C.Bounds.y);
	float tExit = 1e30;
	[unroll] for (uint a = 0u; a < 3u; ++a)
	{
		if (dir[a] > 1e-6)
			tExit = min(tExit, (hi[a] - origin[a]) / dir[a]);
		else if (dir[a] < -1e-6)
			tExit = min(tExit, (lo[a] - origin[a]) / dir[a]);
	}
	return max(tExit, 0.0) + C.Lights.w;
}

#	if defined(FOG_WATER)
// (R8, spec-r6-r8 4.3) One thread per render pixel. A pixel with water in front of its opaque surface: the water point W on this frame's view ray at the
// drawn distance; the four sources that light W most with the water's normal (0, 0, 1) (the fog's rank x the facing term, as TracePointLightsCS ranks a
// surface) get one ray each from W (the 47i water rays: one ray, no denoiser). The surface was drawn from the engine's flat water shapes: the vertex waves
// are not in it (spec 4.3.4: Water.hlsl's 2 % + 4 u tolerance). Ray start: R1's depth error bound (as TracePointLightsCS's water rays), else C.Lights.z.
[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const uint2 size = uint2(C.RenderSize.xy);
	if (any(dtid.xy >= size))
		return;
	uint4 outv = 0u.xxxx;
	uint lit = 0u, unanswered = 0u;  // (R8 telemetry)
	const uint raw = WaterSurface[dtid.xy];
	[branch] if (raw != 0xFFFFFFFFu)
	{
		const float waterDist = asfloat(raw);
		const float2 ndc = ((float2(dtid.xy) + 0.5) * C.RenderSize.zw) * float2(2.0, -2.0) + float2(-1.0, 1.0);
		const float4 nearH = mul(C.InvViewProj, float4(ndc, 0.0, 1.0));
		const float3 nearP = nearH.xyz / nearH.w;
		const float rNear = length(nearP);
		const float3 W = nearP / max(rNear, 1e-6) * waterDist;
		const float3 N = float3(0.0, 0.0, 1.0);
		uint ranked = 0u;  // (R8 telemetry) sources that light W at all
		const uint scan = min(uint(C.Lights.x), 64u);
		const bool interior = (C.Grid.w & kFlagInterior) != 0u;
		float4 best = 0.0.xxxx;
		uint4 bestIdx = 0u.xxxx;
		[loop] for (uint s = 0u; s < scan; ++s)
		{
			const PLSource src = Sources[s];
			if (src.PosRadius.w <= 0.0)
				continue;
			const float3 target = (src.Info.x & kSourceAim) ? src.Spot.xyz : src.PosRadius.xyz;
			const float3 toL = target - W;
			const float facing = dot(N, toL) / max(length(toL), 1e-3);
			if (facing <= 0.0)
				continue;  // the light is below the water surface: not traced from it (lit, as the 47i water rays)
			const float r = Rank(src, W) * facing;
			ranked += r > 1e-4 ? 1u : 0u;
			if (r <= 1e-4 || r <= best.w)
				continue;
			uint at = 3u;
			[unroll] for (uint k = 3u; k > 0u; --k)
			{
				if (r > best[k - 1u]) {
					best[k] = best[k - 1u];
					bestIdx[k] = bestIdx[k - 1u];
					at = k - 1u;
				}
			}
			best[at] = r;
			bestIdx[at] = s + 1u;
		}
		const float start = (C.Grid.w & kFlagRayStart) != 0u ? RayOriginDepthError(waterDist, rNear) : RayOriginOldOffset(C.Lights.z);  // (A2) RayOriginTable rows
		const float3 origin = RayOriginScene(W, N, start);
		const float footprint = max(waterDist * 2.0 * C.RenderSize.w, 1.0);
		[loop] for (uint k = 0u; k < 4u; ++k)
		{
			if (bestIdx[k] == 0u)
				break;
			const PLSource src = Sources[bestIdx[k] - 1u];
			const bool beamLike = (src.Info.x & (kSourceBeam | kSourceAim)) != 0u;
			const float3 target = (src.Info.x & kSourceAim) ? src.Spot.xyz : src.PosRadius.xyz;
#if RO_RAY_SEGMENT
			// (U2) The segment's arm: the water point's segment to the lamp's point (its fixture clearance, its former "lit within 1 unit", an interior
			// beam's box exit; RayOriginTable.hlsli RaySegmentOf). The switched-off arm as before (contract E2).
			const bool segArm = (C.Grid.w & (kFlagRayStart | kFlagCharTable)) == (kFlagRayStart | kFlagCharTable);
			g_roSegArm = segArm;
			RaySegment seg = (RaySegment)0;  // made in the segment's arm only
			[branch] if (segArm)
			{
				seg = RaySegmentOf(RaySurfaceMake(W, N, RayOriginDepthError(waterDist, rNear), kRaySurfOpaque),
					RayTargetInBox(RayTargetLamp(target, max(asfloat(src.Info.y), 0.0), 1.0), beamLike && interior, float3(C.Rect.x, C.Rect.y, C.Bounds.x),
						float3(C.Rect.z, C.Rect.w, C.Bounds.y), C.Lights.w));
			}
			[branch] if (segArm && seg.state == kRaySegNone)
			{
				outv[k] = 0u;  // (U2-3) no valid segment: no sample for this light (no source in the slot)
				continue;
			}
			const float3 L = target - origin;
			const float len = length(L);
			const float3 dir = segArm ? seg.dir : L / max(len, 1e-3);
			float tMax = segArm ? seg.tMax : len - max(asfloat(src.Info.y), 0.0);
			if (beamLike && interior && !segArm)
				tMax = min(tMax, ExitDistance(origin, dir));
			float v = 1.0;
			[branch] if (segArm ? seg.state == kRaySegEmit : tMax > 1.0)
#else
			const float3 L = target - origin;
			const float len = length(L);
			const float3 dir = L / max(len, 1e-3);
			float tMax = len - max(asfloat(src.Info.y), 0.0);
			if (beamLike && interior)
				tMax = min(tMax, ExitDistance(origin, dir));
			float v = 1.0;
			[branch] if (tMax > 1.0)
#endif
			{
				ReceiverCtx rc = (ReceiverCtx)0;
#if RO_RAY_SEGMENT
				rc.P = segArm ? seg.origin : origin;
				rc.tMin = segArm ? seg.tMin : 0.0;
#else
				rc.P = origin;
#endif
				rc.receiverClass = kRcFroxel;
				rc.flags = beamLike ? kBeamCull : RAY_FLAG_NONE;
				rc.mask = kSceneMask | (((C.Grid.w & kFlagCharTable) != 0u && src.Info.w == 0u && (src.Info.x & kSourceNoPlayer) == 0u) ? kCharacterMasks : 0u);
				rc.footprint = footprint;
				LightSample light = (LightSample)0;
				light.ref = bestIdx[k];
				light.L = dir;
				light.dist = tMax;
				if (LightVisibility(rc, light, kLvFroxelLight).V == 0.0)
					v = float(src.Info.x >> 24u) * (1.0 / 255.0);  // (53q) Steady Light Shadows: 1 - the source strength (0 at full)
			}
			outv[k] = (bestIdx[k] & 0x7Fu) | (uint(saturate(v) * 511.0 + 0.5) << 7u);
		}
		unanswered = ranked > 4u ? ranked - 4u : 0u;
		lit = bestIdx.x != 0u ? 1u : 0u;
	}
	WaterOwn[dtid.xy] = outv;
	CountAdd(3u, lit);
	CountAdd(4u, unanswered);
	CountAdd(5u, unanswered != 0u ? 1u : 0u);
#if RO_RAY_SEGMENT
	RO_SEG_COUNTERS_FLUSH(FogCount, 8u);  // (U2-3) words 8 - 12: the ray segment's counters (Backend kSegFog)
#endif
	if (all(dtid.xy == 0u))
		FogCount.InterlockedAdd(6u * 4u, 1u);
}
#	else
[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const uint2 halfGrid = (C.Grid.xy + 1u) / 2u;
	if (any(dtid.xy >= halfGrid))
		return;
	const uint z0 = dtid.z * kSlicesPerThread;
	if (z0 >= C.Grid.z)
		return;
	const float2 invGrid = 1.0 / float2(C.Grid.xy);
	const float2 uv0 = float2(dtid.xy * 2u) * invGrid;
	const float2 uv1 = min(float2(dtid.xy * 2u + 2u) * invGrid, 1.0);
	const float farDepth = TileFarDepth(uv0, uv1);
	const uint frame = uint(C.Camera.w);
	const uint scan = min(uint(C.Lights.x), 64u);
	const bool interior = (C.Grid.w & kFlagInterior) != 0u;
	const bool rest = (C.Grid.w & kFlagRest) != 0u;  // (R8)
	uint cellsLit = 0u, cellsRest = 0u;  // (R8 telemetry)

	[loop] for (uint i = 0u; i < kSlicesPerThread; ++i)
	{
		const uint z = z0 + i;
		if (z >= C.Grid.z)
			break;
		const uint2 outP = uint2(dtid.x, dtid.y + halfGrid.y * z);
		float4 vis = 1.0.xxxx;
		uint4 ids = 0u.xxxx;
		const float frontDepth = SliceDepth(float(z));
		[branch] if (farDepth >= 0.999999 || DeviceDepth(frontDepth) <= farDepth)
		{
			const float3 j = CellJitter(uint3(dtid.xy, z), frame);
			const float2 gridUV = lerp(uv0, uv1, j.xy);
			const float viewDepth = SliceDepth(float(z) + j.z);
			const float3 P = GridPosition(gridUV, viewDepth);
			const float3 Pc = GridPosition((uv0 + uv1) * 0.5, SliceDepth(float(z) + 0.5));
			// The four sources that light the texel's centre most (insertion into a sorted list).
			float4 best = 0.0.xxxx;
			uint4 bestIdx = 0u.xxxx;
			[branch] if (!rest)
			{
				[loop] for (uint s = 0u; s < scan; ++s)
				{
					const PLSource src = Sources[s];
					if (src.PosRadius.w <= 0.0)
						continue;
					const float r = Rank(src, Pc);
					if (r <= 1e-4 || r <= best.w)
						continue;
					uint at = 3u;
					[unroll] for (uint k = 3u; k > 0u; --k)
					{
						if (r > best[k - 1u]) {
							best[k] = best[k - 1u];
							bestIdx[k] = bestIdx[k - 1u];
							at = k - 1u;
						}
					}
					best[at] = r;
					bestIdx[at] = s + 1u;
				}
			}
			else
			{
				// (R8) The three strongest; every other source with a rank enters the reservoir (the one pushed out of the three included).
				float restSum = 0.0;
				uint restIdx = 0u;
				uint rng = HashUint(dtid.x * 73856093u ^ dtid.y * 19349663u ^ z * 83492791u ^ frame * 2654435761u ^ 0x5bd1e995u);
				[loop] for (uint s = 0u; s < scan; ++s)
				{
					const PLSource src = Sources[s];
					if (src.PosRadius.w <= 0.0)
						continue;
					const float r = Rank(src, Pc);
					if (r <= 1e-4)
						continue;
					float candR = r;
					uint candIdx = s + 1u;
					[branch] if (r > best.z)
					{
						candR = best.z;
						candIdx = bestIdx.z;
						uint at = 2u;
						[unroll] for (uint k = 2u; k > 0u; --k)
						{
							if (r > best[k - 1u]) {
								best[k] = best[k - 1u];
								bestIdx[k] = bestIdx[k - 1u];
								at = k - 1u;
							}
						}
						best[at] = r;
						bestIdx[at] = s + 1u;
					}
					[branch] if (candIdx != 0u)
					{
						restSum += candR;
						rng = HashUint(rng + candIdx);
						if (float(rng >> 8u) * (1.0 / 16777216.0) * restSum < candR)
							restIdx = candIdx;
					}
				}
				bestIdx.w = restIdx;
			}
			const float footprint = max(viewDepth * 32.0 * C.RenderSize.w, 1.0);
			[loop] for (uint k = 0u; k < 4u; ++k)
			{
				if (bestIdx[k] == 0u)
					break;
				const PLSource src = Sources[bestIdx[k] - 1u];
				const bool beamLike = (src.Info.x & (kSourceBeam | kSourceAim)) != 0u;
				const float3 target = (src.Info.x & kSourceAim) ? src.Spot.xyz : src.PosRadius.xyz;
#if RO_RAY_SEGMENT
				// (U2) The segment's arm: the froxel point (a point in air: no offset) to the lamp's point, its fixture clearance, its former "lit within
				// 1 unit", an interior beam's box exit (RayOriginTable.hlsli RaySegmentOf). The switched-off arm as before (contract E2).
				const bool segArm = (C.Grid.w & (kFlagRayStart | kFlagCharTable)) == (kFlagRayStart | kFlagCharTable);
				g_roSegArm = segArm;
				RaySegment seg = (RaySegment)0;  // made in the segment's arm only
				[branch] if (segArm)
				{
					seg = RaySegmentOf(RaySurfaceMake(P, 0.0, 0.0, kRaySurfAir),
						RayTargetInBox(RayTargetLamp(target, max(asfloat(src.Info.y), 0.0), 1.0), beamLike && interior, float3(C.Rect.x, C.Rect.y, C.Bounds.x),
							float3(C.Rect.z, C.Rect.w, C.Bounds.y), C.Lights.w));
				}
				[branch] if (segArm && seg.state == kRaySegNone)
				{
					ids[k] = 0u;  // (U2-3) no valid segment: no sample for this light (no light in the slot)
					continue;
				}
				const float3 L = target - P;
				const float len = length(L);
				const float3 dir = segArm ? seg.dir : L / max(len, 1e-3);
				const float start = (C.Grid.w & kFlagRayStart) != 0u ? kRoAirStart : RayOriginOldOffset(C.Lights.z);  // (A2) RayOriginTable rows
				const float3 origin = segArm ? seg.origin : RayOriginAlong(P, dir, start);
				float tMax = segArm ? seg.tMax : len - start - max(asfloat(src.Info.y), 0.0);
				if (beamLike && interior && !segArm)
					tMax = min(tMax, ExitDistance(origin, dir));
				ids[k] = (rest && k == 3u) ? kRestId : bestIdx[k];  // (R8) slot 3: the rest ratio
				if (segArm ? seg.state != kRaySegEmit : tMax <= 1.0)
					continue;  // inside the fixture's clearance: lit
				ReceiverCtx rc = (ReceiverCtx)0;
				rc.P = origin;
				rc.tMin = segArm ? seg.tMin : 0.0;
#else
				const float3 L = target - P;
				const float len = length(L);
				const float3 dir = L / max(len, 1e-3);
				const float start = (C.Grid.w & kFlagRayStart) != 0u ? kRoAirStart : RayOriginOldOffset(C.Lights.z);  // (A2) RayOriginTable rows
				const float3 origin = RayOriginAlong(P, dir, start);
				float tMax = len - start - max(asfloat(src.Info.y), 0.0);
				if (beamLike && interior)
					tMax = min(tMax, ExitDistance(origin, dir));
				ids[k] = (rest && k == 3u) ? kRestId : bestIdx[k];  // (R8) slot 3: the rest ratio
				if (tMax <= 1.0)
					continue;  // inside the fixture's clearance: lit
				ReceiverCtx rc = (ReceiverCtx)0;
				rc.P = origin;
#endif
				rc.receiverClass = kRcFroxel;
				rc.flags = beamLike ? kBeamCull : RAY_FLAG_NONE;
				rc.mask = kSceneMask | (((C.Grid.w & kFlagCharTable) != 0u && src.Info.w == 0u && (src.Info.x & kSourceNoPlayer) == 0u) ? kCharacterMasks : 0u);
				rc.footprint = footprint;
				LightSample light = (LightSample)0;
				light.ref = bestIdx[k];
				light.L = dir;
				light.dist = tMax;
				if (LightVisibility(rc, light, kLvFroxelLight).V == 0.0)
					vis[k] = float(src.Info.x >> 24u) * (1.0 / 255.0);  // (53q) Steady Light Shadows: 1 - the source strength (0 at full, as before)
			}
		}
		FogLightVis[outP] = vis;
		FogLightId[outP] = float4(ids) / 255.0;
		cellsLit += ids.x != 0u ? 1u : 0u;
		cellsRest += ids.w == kRestId ? 1u : 0u;
	}
#if RO_RAY_SEGMENT
	RO_SEG_COUNTERS_FLUSH(FogCount, 8u);  // (U2-3) words 8 - 12: the ray segment's counters (Backend kSegFog)
#endif
	[branch] if (rest)  // (R8 telemetry) uniform: the old arm writes nothing
	{
		CountAdd(0u, cellsLit);
		CountAdd(1u, cellsRest);
		if (all(dtid == 0u))
			FogCount.InterlockedAdd(2u * 4u, 1u);
	}
}
#	endif  // FOG_WATER
#else
[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= C.Grid.xy))
		return;
	const uint z0 = dtid.z * kSlicesPerThread;
	if (z0 >= C.Grid.z)
		return;
	const float2 invGrid = 1.0 / float2(C.Grid.xy);
	const float2 uv0 = float2(dtid.xy) * invGrid;
	const float2 uv1 = float2(dtid.xy + 1u) * invGrid;
	const float farDepth = TileFarDepth(uv0, uv1);
	const uint frame = uint(C.Camera.w);
	const float3 toSun = normalize(C.ToSun.xyz);

	[loop] for (uint i = 0u; i < kSlicesPerThread; i += 2u)
	{
		const uint zPair = z0 + i;
		if (zPair >= C.Grid.z)
			break;
		float4 outValue = float4(1.0, 0.0, 1.0, 0.0);
		[unroll] for (uint h = 0u; h < 2u; ++h)
		{
			const uint z = zPair + h;
			if (z >= C.Grid.z)
				break;
			const float frontDepth = SliceDepth(float(z));
			if (farDepth < 0.999999 && DeviceDepth(frontDepth) > farDepth)
				continue;  // behind the opaque surface of the tile: no data
			const float3 j = CellJitter(uint3(dtid.xy, z), frame);
			const float viewDepth = SliceDepth(float(z) + j.z);
			const float3 P = GridPosition(lerp(uv0, uv1, j.xy), viewDepth);
			const float trust = Coverage(P);
			if (trust <= 0.0)
				continue;
			const float footprint = max(viewDepth * 16.0 * C.RenderSize.w, 1.0);
			LightSample sun = (LightSample)0;
			sun.L = toSun;
			sun.dist = C.ToSun.w;
			ReceiverCtx rc = (ReceiverCtx)0;
#if RO_RAY_SEGMENT
			// (U2) The segment's arm: the froxel point (in air) toward the sun, to the scene bound C.ToSun.w (RayOriginTable.hlsli RaySegmentOf).
			g_roSegArm = (C.Grid.w & (kFlagRayStart | kFlagCharTable)) == (kFlagRayStart | kFlagCharTable);
			[branch] if (g_roSegArm)
			{
				const RaySegment seg = RaySegmentOf(RaySurfaceMake(P, 0.0, 0.0, kRaySurfAir), RayTargetToward(toSun, C.ToSun.w));
				if (seg.state == kRaySegNone)
					continue;  // (U2-3) no valid segment: no sample in this cell (its trust stays 0: no data)
				rc.P = seg.origin;
				rc.tMin = seg.tMin;
				sun.L = seg.dir;
				sun.dist = seg.tMax;
			}
			else
			{
				rc.P = RayOriginAlong(P, toSun, (C.Grid.w & kFlagRayStart) != 0u ? kRoAirStart : RayOriginOldOffset(C.Lights.z));  // (A2) RayOriginTable rows
			}
#else
			rc.P = RayOriginAlong(P, toSun, (C.Grid.w & kFlagRayStart) != 0u ? kRoAirStart : RayOriginOldOffset(C.Lights.z));  // (A2) RayOriginTable rows
#endif
			rc.receiverClass = kRcFroxel;
			rc.mask = kSunMask;
			rc.footprint = footprint;
			const bool blocked = LightVisibility(rc, sun, kLvFroxelSun).V == 0.0;
			if (h == 0u)
				outValue.xy = float2(blocked ? 0.0 : 1.0, trust);
			else
				outValue.zw = float2(blocked ? 0.0 : 1.0, trust);
		}
		FogSun[uint2(dtid.x, dtid.y + C.Grid.y * (zPair / 2u))] = outValue;
	}
}
#endif
