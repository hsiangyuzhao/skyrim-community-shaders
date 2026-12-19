#include "Common/Color.hlsli"
#include "Common/Math.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"

TextureCube<float4> EnvTexture : register(t0);
RWTexture2D<sh2> IBLTexture : register(u0);

SamplerState LinearSampler : register(s0);

#if defined(IBL_FOLLOW_POSITION)
// (53y) "Ambient Follows Position, Not View". The Dynamic Cubemaps capture rewrites the directions on screen and keeps every other texel
// until a loading screen, so the plain integral below follows the viewing history: directions behind the camera keep colours captured in
// other rooms, the infill of uncaptured texels is dominated by what is on screen, and 256 point samples alias small bright patches.
// This variant integrates 4096 samples; per sample a validity v from where the texel was captured (DynamicCubemapValidity: the capture
// anchor, i.e. the player's position then) against where the player stands now, as a parallax ratio |anchor now - anchor then| /
// |hit point - anchor then|; the captured colour itself is the capture's own (Raw / coverage), not the on-screen-weighted infill.
// The rest (1 - v; texels never captured since the reset only with "Fill Directions Never Seen", else they keep the 53u infill) goes to
// a fallback: the valid texels' own level (a mean clamped against
// their log-average, so one bright patch cannot set it), distributed with the DefaultCubemap's directional shape (the shape 53u's infill
// already uses). The level and the output are smoothed in time (History). See specs/spec-batch53y.md.
TextureCube<float4> RawTexture : register(t1);       // envCaptureRaw(Reflections)Texture: linear colour, a = coverage (blended)
TextureCube<float4> PositionTexture : register(t2);  // envCapturePosition(Reflections)Texture: hit point - capture eye, km; w = in range
TextureCube<float4> ValidityTexture : register(t3);  // envCaptureValidity(Reflections)Texture: anchor xyz, clock (0 never, < 0 sky)
TextureCube<float4> DefaultCubemap : register(t4);   // Dynamic Cubemaps' default cube (InferCubemapCS' infill shape)
RWStructuredBuffer<float4> History : register(u1);   // per probe 8 entries: [0..2] output sh2 R G B, [3] level rgb + valid, [4] x shape mean, y output valid
SamplerState PointSampler : register(s1);

cbuffer FollowData : register(b0)
{
	float3 CaptureEye;  // the eye position the Position cube is relative to (the last capture of this chain)
	uint ProbeIndex;
	float3 AnchorNow;  // the player's world position now
	uint ResetHistory;  // the capture was cleared (loading screen) or the rule was just switched on
	float LevelAlpha;   // 1 - exp(-dt / 1 s)
	float OutputAlpha;  // 1 - exp(-dt / 0.5 s)
	float ParallaxStart;
	float ParallaxEnd;
	float MinDistance;
	float LevelClamp;
	float CoverageFull;
	uint FillNeverSeen;  // "Fill Directions Never Seen": 0 = never-captured texels keep the 53u infill (default), 1 = they take the fallback
#	if defined(IBL_FOLLOW_LOCAL)
	float HereRadius;  // (53ab) game units: a texel captured within this of where the player stands counts as "fresh" (readout / map only)
	uint FaceSize;     // (53ab) IBL_FOLLOW_VIEW: atlas cell size in pixels
	float2 FollowPad;
#	endif
};
#	if defined(IBL_FOLLOW_LOCAL)
// (53ab) envCaptureLocal(Reflections)Texture (UpdateCubemapCS): rgb = the capture's colour (linear, like Raw) whose history restarts when the
// capture position moved by more than half the stored hit distance, a = the exact distance from the capture anchor to the hit (game units).
TextureCube<float4> LocalTexture : register(t5);
#		if defined(IBL_FOLLOW_DEBUG)
RWStructuredBuffer<float4> Stats : register(u2);  // per probe 16 entries, see the end of main
#		endif
#		if defined(IBL_FOLLOW_VIEW)
RWTexture2D<unorm float4> ValidityAtlas : register(u0);
#		endif
#	endif

#	ifndef IBL_FOLLOW_SUB
#		define IBL_FOLLOW_SUB 4  // sub-samples per thread and axis (4 -> 4096 samples)
#	endif
#	define SUB IBL_FOLLOW_SUB
#	define SUBS (SUB * SUB)
groupshared sh2 sharedFR[256];
groupshared sh2 sharedFG[256];
groupshared sh2 sharedFB[256];
groupshared float4 sharedS[256];
#endif

// Performance optimization: Use 16x16 samples (256 total) instead of 32x32 (1024)
// Quality difference is negligible but performance gain is ~4x
#define AXIS_SAMPLE_COUNT 16
#define TOTAL_SAMPLES (AXIS_SAMPLE_COUNT * AXIS_SAMPLE_COUNT)

// Shared memory for parallel reduction - each thread gets its own slot
groupshared sh2 sharedR[TOTAL_SAMPLES];
groupshared sh2 sharedG[TOTAL_SAMPLES];
groupshared sh2 sharedB[TOTAL_SAMPLES];

#if !defined(IBL_FOLLOW_POSITION)
// (54o, official #3218) 16x16 threads, each integrating a stratified 4x4 patch of its cell (4096 samples): a single point
// sample per cell aliases small bright features (the sun disc, sunlit cloud edges) into a biased, view-dependent SH that
// flickers. Same cell order and sub-sample placement as upstream's GetUniformSphereCellSample, written inline here because
// SphericalHarmonics.hlsli is a Lighting include. The Follow Position variants below already integrate 4x4 per thread.
#define AXIS_SUBSAMPLE_COUNT 4
[numthreads(AXIS_SAMPLE_COUNT, AXIS_SAMPLE_COUNT, 1)]
void main(uint3 dispatchID : SV_DispatchThreadID, uint groupIndex : SV_GroupIndex) {
	// Note: No bounds check needed since we dispatch exactly AXIS_SAMPLE_COUNT x AXIS_SAMPLE_COUNT threads
	uint az = dispatchID.x;
	uint ze = dispatchID.y;

	const float rcpAxisSampleCount = rcp((float)AXIS_SAMPLE_COUNT);
	const float rcpAxisSubsampleCount = rcp((float)AXIS_SUBSAMPLE_COUNT);
	const float shFactor = 4.0 * Math::PI * rcpAxisSampleCount * rcpAxisSampleCount * rcpAxisSubsampleCount * rcpAxisSubsampleCount;

	sh2 contributionR = SphericalHarmonics::Zero();
	sh2 contributionG = SphericalHarmonics::Zero();
	sh2 contributionB = SphericalHarmonics::Zero();
	[unroll] for (uint sy = 0; sy < AXIS_SUBSAMPLE_COUNT; ++sy)
	{
		[unroll] for (uint sx = 0; sx < AXIS_SUBSAMPLE_COUNT; ++sx)
		{
			const float2 sampleCoord = (float2(az, ze) + (float2(sx, sy) + 0.5) / AXIS_SUBSAMPLE_COUNT) / AXIS_SAMPLE_COUNT;
			float3 rayDir = SphericalHarmonics::GetUniformSphereSample(sampleCoord.x, sampleCoord.y);
			float3 color = EnvTexture.SampleLevel(LinearSampler, -rayDir, 0).xyz;
			sh2 sh = SphericalHarmonics::Evaluate(rayDir);
			contributionR = SphericalHarmonics::Add(contributionR, SphericalHarmonics::Scale(sh, color.r * shFactor));
			contributionG = SphericalHarmonics::Add(contributionG, SphericalHarmonics::Scale(sh, color.g * shFactor));
			contributionB = SphericalHarmonics::Add(contributionB, SphericalHarmonics::Scale(sh, color.b * shFactor));
		}
	}

	// Store each thread's contribution in shared memory
	sharedR[groupIndex] = contributionR;
	sharedG[groupIndex] = contributionG;
	sharedB[groupIndex] = contributionB;

	GroupMemoryBarrierWithGroupSync();

	// Parallel reduction using tree-based approach (compatible with DirectX 11)
	// Reduce 256 values down to 1 using logarithmic steps
	[unroll] for (uint stride = TOTAL_SAMPLES / 2; stride > 0; stride >>= 1) {
		if (groupIndex < stride) {
			sharedR[groupIndex] = SphericalHarmonics::Add(sharedR[groupIndex], sharedR[groupIndex + stride]);
			sharedG[groupIndex] = SphericalHarmonics::Add(sharedG[groupIndex], sharedG[groupIndex + stride]);
			sharedB[groupIndex] = SphericalHarmonics::Add(sharedB[groupIndex], sharedB[groupIndex + stride]);
		}
		GroupMemoryBarrierWithGroupSync();
	}

	// Only first thread writes the final accumulated result
	if (groupIndex == 0) {
		IBLTexture[int2(0, 0)] = sharedR[0];
		IBLTexture[int2(1, 0)] = sharedG[0];
		IBLTexture[int2(2, 0)] = sharedB[0];
	}
}
#elif !defined(IBL_FOLLOW_LOCAL)
[numthreads(AXIS_SAMPLE_COUNT, AXIS_SAMPLE_COUNT, 1)]
void main(uint3 dispatchID : SV_DispatchThreadID, uint groupIndex : SV_GroupIndex) {
	const float rcpAxis = rcp((float)(AXIS_SAMPLE_COUNT * SUB));
	const float shFactor = 4.0 * Math::PI * rcpAxis * rcpAxis;

	sh2 vR = 0, vG = 0, vB = 0;  // valid part: v x captured colour
	sh2 fR = 0, fG = 0, fB = 0;  // fallback part: (1 - v) x shape
	float coverage = 0.0, logSum = 0.0, shapeSum = 0.0;
	float4 local[SUBS];  // captured colour (rgb) and v of each sub-sample, for the clamped level below

	[unroll] for (uint s = 0; s < SUBS; s++) {
		float2 sampleCoord = (float2(dispatchID.x * SUB + (s % SUB), dispatchID.y * SUB + (s / SUB)) + 0.5) * rcpAxis;
		float3 rayDir = SphericalHarmonics::GetUniformSphereSample(sampleCoord.x, sampleCoord.y);
		float3 cubeDir = -rayDir;

		float3 color = EnvTexture.SampleLevel(LinearSampler, cubeDir, 0).xyz;
		float4 validity = ValidityTexture.SampleLevel(PointSampler, cubeDir, 0);
		float v = 0.0;
		[branch] if (validity.w < 0.0)
		{
			v = 1.0;  // seen as sky by a capture without sky: the infill is the design answer there
		}
		else if (validity.w > 0.0)
		{
			v = 1.0;
			float4 raw = RawTexture.SampleLevel(PointSampler, cubeDir, 0);
			[branch] if (raw.a > 0.01)
			{
				color = lerp(color, Color::IrradianceToGamma(raw.rgb / max(raw.a, 1e-4)), saturate(raw.a * 2.0));
				float4 position = PositionTexture.SampleLevel(PointSampler, cubeDir, 0);
				[branch] if (position.w > 0.5)
				{
					float3 hit = position.xyz * 1000.0 + CaptureEye;
					float parallax = length(AnchorNow - validity.xyz) / max(length(hit - validity.xyz), MinDistance);
					v = 1.0 - smoothstep(ParallaxStart, ParallaxEnd, parallax);
				}
			}
		}
		float statWeight = v;  // weight in the level statistics (never-captured texels kept as in 53u do not count)
		[flatten] if (validity.w == 0.0 && FillNeverSeen == 0)
			v = 1.0;  // the 53u infill, as is
		color = max(color, 0.0);
		float3 shape = DefaultCubemap.SampleLevel(LinearSampler, cubeDir, 0).xyz;

		sh2 sh = SphericalHarmonics::Evaluate(rayDir);
		vR += sh * (v * color.r * shFactor);
		vG += sh * (v * color.g * shFactor);
		vB += sh * (v * color.b * shFactor);
		fR += sh * ((1.0 - v) * shape.r * shFactor);
		fG += sh * ((1.0 - v) * shape.g * shFactor);
		fB += sh * ((1.0 - v) * shape.b * shFactor);
		coverage += statWeight;
		logSum += statWeight * log(Color::RGBToLuminance(color) + 1e-4);
		shapeSum += statWeight * Color::RGBToLuminance(shape);
		local[s] = float4(color, statWeight);
	}

	sharedR[groupIndex] = vR;
	sharedG[groupIndex] = vG;
	sharedB[groupIndex] = vB;
	sharedFR[groupIndex] = fR;
	sharedFG[groupIndex] = fG;
	sharedFB[groupIndex] = fB;
	sharedS[groupIndex] = float4(coverage, logSum, shapeSum, 0.0);
	GroupMemoryBarrierWithGroupSync();

	[unroll] for (uint stride = TOTAL_SAMPLES / 2; stride > 0; stride >>= 1) {
		if (groupIndex < stride) {
			sharedR[groupIndex] += sharedR[groupIndex + stride];
			sharedG[groupIndex] += sharedG[groupIndex + stride];
			sharedB[groupIndex] += sharedB[groupIndex + stride];
			sharedFR[groupIndex] += sharedFR[groupIndex + stride];
			sharedFG[groupIndex] += sharedFG[groupIndex + stride];
			sharedFB[groupIndex] += sharedFB[groupIndex + stride];
			sharedS[groupIndex] += sharedS[groupIndex + stride];
		}
		GroupMemoryBarrierWithGroupSync();
	}

	const float4 totals = sharedS[0];  // coverage, log sum, shape sum
	GroupMemoryBarrierWithGroupSync();

	// The valid texels' level: their mean colour, each sample clamped to LevelClamp x the log-average (the key) first.
	const float key = totals.x > 0.0 ? exp(totals.y / totals.x) : 0.0;
	float3 level = 0.0;
	[unroll] for (uint k = 0; k < SUBS; k++) {
		const float luminance = Color::RGBToLuminance(local[k].rgb);
		const float clampScale = luminance > LevelClamp * key ? LevelClamp * key / luminance : 1.0;
		level += local[k].a * local[k].rgb * clampScale;
	}
	sharedS[groupIndex] = float4(level, 0.0);
	GroupMemoryBarrierWithGroupSync();
	[unroll] for (uint stride2 = TOTAL_SAMPLES / 2; stride2 > 0; stride2 >>= 1) {
		if (groupIndex < stride2)
			sharedS[groupIndex] += sharedS[groupIndex + stride2];
		GroupMemoryBarrierWithGroupSync();
	}

	if (groupIndex == 0) {
		const uint base = ProbeIndex * 8;
		float4 levelHistory = History[base + 3];  // rgb, valid
		float4 misc = History[base + 4];          // x shape mean, y output valid
		if (ResetHistory != 0) {
			levelHistory.w = 0.0;
			misc.x = 0.0;
		}
		const float totalSamples = (float)(TOTAL_SAMPLES * SUBS);
		const float coverageShare = totals.x / totalSamples;
		const float3 levelNow = totals.x > 0.0 ? sharedS[0].rgb / totals.x : 0.0;
		bool snap = false;
		if (levelHistory.w < 0.5) {
			if (coverageShare > 0.02) {
				levelHistory = float4(levelNow, 1.0);
				snap = true;
			}
		} else if (totals.x > 0.0) {
			levelHistory.rgb += (levelNow - levelHistory.rgb) * (LevelAlpha * saturate(coverageShare / CoverageFull));
		}

		sh2 outR = History[base + 0], outG = History[base + 1], outB = History[base + 2];
		if (levelHistory.w > 0.5) {
			if (totals.x > 0.0) {
				const float shapeMean = max(totals.z / totals.x, 1e-3);
				misc.x = misc.x > 0.0 ? lerp(misc.x, shapeMean, 0.2) : shapeMean;
			}
			const float3 fallbackScale = levelHistory.rgb / max(misc.x, 1e-3);
			const sh2 newR = sharedR[0] + sharedFR[0] * fallbackScale.r;
			const sh2 newG = sharedG[0] + sharedFG[0] * fallbackScale.g;
			const sh2 newB = sharedB[0] + sharedFB[0] * fallbackScale.b;
			if (snap || misc.y < 0.5) {
				outR = newR;
				outG = newG;
				outB = newB;
			} else {
				outR = lerp(outR, newR, OutputAlpha);
				outG = lerp(outG, newG, OutputAlpha);
				outB = lerp(outB, newB, OutputAlpha);
			}
			misc.y = 1.0;
			History[base + 0] = outR;
			History[base + 1] = outG;
			History[base + 2] = outB;
		}
		// else: nothing valid since the reset yet; the previous output is held (zero before the first one).
		History[base + 3] = levelHistory;
		History[base + 4] = misc;
		IBLTexture[int2(0, 0)] = outR;
		IBLTexture[int2(1, 0)] = outG;
		IBLTexture[int2(2, 0)] = outB;
	}
}
#elif defined(IBL_FOLLOW_VIEW)
// (53ab) Image Based Lighting > Diagnostics: the validity map of the plain capture, the six faces as a 3 x 2 atlas (faces 0 1 2 / 3 4 5, as
// Dynamic Cubemaps' face preview). Colour = how DiffuseIBLCS (IBL_FOLLOW_LOCAL) weighs the texel: green = captured near where the player
// stands, yellow = captured elsewhere but still valid (the surface is far enough for the move not to matter), red = stale (replaced by the
// fallback), purple = never captured since the loading screen (infill, colour taken from the valid texels), blue = seen as sky.
// Brightness = how far from here the texel was captured (full within HereRadius, dimmer up to 4096 units away). Debug only.
float3 FollowViewVector(uint face, float2 st)
{
	const float2 uv = 2.0 * float2(st.x, 1.0 - st.y) - 1.0;
	float3 result = 0.0;
	switch (face) {
	case 0:
		result = float3(1.0, uv.y, -uv.x);
		break;
	case 1:
		result = float3(-1.0, uv.y, uv.x);
		break;
	case 2:
		result = float3(uv.x, 1.0, -uv.y);
		break;
	case 3:
		result = float3(uv.x, -1.0, uv.y);
		break;
	case 4:
		result = float3(uv.x, uv.y, 1.0);
		break;
	default:
		result = float3(-uv.x, uv.y, -1.0);
		break;
	}
	return normalize(result);
}

[numthreads(8, 8, 1)] void main(uint3 id
								: SV_DispatchThreadID) {
	if (id.x >= FaceSize * 3u || id.y >= FaceSize * 2u)
		return;
	const uint face = id.x / FaceSize + 3u * (id.y / FaceSize);
	const float2 st = (float2(id.xy % FaceSize) + 0.5) / float(FaceSize);
	const float3 cubeDir = FollowViewVector(face, st);
	const float4 validity = ValidityTexture.SampleLevel(PointSampler, cubeDir, 0);
	float3 c = float3(0.55, 0.2, 0.75);  // never captured
	if (validity.w < 0.0) {
		c = float3(0.2, 0.45, 1.0);  // sky
	} else if (validity.w > 0.0) {
		const float4 loc = LocalTexture.SampleLevel(PointSampler, cubeDir, 0);
		const float moved = length(AnchorNow - validity.xyz);
		const float v = 1.0 - smoothstep(ParallaxStart, ParallaxEnd, moved / max(loc.a, MinDistance));
		const float3 valid = moved <= HereRadius ? float3(0.1, 1.0, 0.15) : float3(1.0, 0.85, 0.1);
		c = lerp(float3(1.0, 0.1, 0.1), valid, v);
		const float far = saturate(log2(max(moved, HereRadius) / max(HereRadius, 1.0)) / 6.0);
		c *= 1.0 - 0.8 * far;
	}
	ValidityAtlas[id.xy] = float4(c, 1.0);
}
#else
// (53ab) "Forget Colour From Other Rooms" (IBL_FOLLOW_LOCAL), on top of 53y's rule above (see specs/spec-batch53ab.md):
// 1. Captured texels read the local cube (UpdateCubemapCS): a colour whose history restarts when the capture position moved (so it never
//    mixes two rooms), and the exact hit distance from that capture's anchor for the parallax test. 53y read the Position cube, a running
//    blend from the cleared 0: a texel captured once had w = 0.5 and failed the "in range" test (no parallax check at all), and its hit
//    point was pulled towards the eye.
// 2. Directions never captured since the reset (Fill Directions Never Seen off: 53y kept the 53u infill) keep the infill's brightness but
//    take their colour from the valid texels: a normalized convolution (Knutsson & Westin 1993, "Normalized and differential convolution")
//    of the valid colour with the cardioid kernel (1 + cos) / 4 pi, exact in sh2 (band 1 x 1/3), confidence = each texel's validity. The
//    infill is InferCubemapCS' blur of the whole stale cube, so it carried the colour of the rooms walked through (the warm-tint memory).
#	if defined(IBL_FOLLOW_DEBUG)
void FollowGroupAdd(float3 a_dir, float3 a_direct, float3 a_fallback, inout float3 a_v0, inout float3 a_v1, inout float3 a_v2, inout float3 a_f0, inout float3 a_f1, inout float3 a_f2)
{
	// up / down / horizontal by what the texel shows (world z)
	if (a_dir.z > 0.5) {
		a_v0 += a_direct;
		a_f0 += a_fallback;
	} else if (a_dir.z < -0.5) {
		a_v1 += a_direct;
		a_f1 += a_fallback;
	} else {
		a_v2 += a_direct;
		a_f2 += a_fallback;
	}
}
#	endif

[numthreads(AXIS_SAMPLE_COUNT, AXIS_SAMPLE_COUNT, 1)]
void main(uint3 dispatchID : SV_DispatchThreadID, uint groupIndex : SV_GroupIndex) {
	const float rcpAxis = rcp((float)(AXIS_SAMPLE_COUNT * SUB));
	const float shFactor = 4.0 * Math::PI * rcpAxis * rcpAxis;

	sh2 vR = 0, vG = 0, vB = 0;  // valid part: v x captured colour (never-captured texels excluded, added below)
	sh2 fR = 0, fG = 0, fB = 0;  // fallback part: (1 - v) x shape
	sh2 wSH = 0;                 // the validity's own projection (the normalized convolution's denominator)
	float coverage = 0.0, logSum = 0.0, shapeSum = 0.0;
	float4 local[SUBS];  // colour (rgb) and v of each sub-sample
	uint neverMask = 0;  // sub-samples never captured, coloured by the convolution below

	[unroll] for (uint s = 0; s < SUBS; s++) {
		float2 sampleCoord = (float2(dispatchID.x * SUB + (s % SUB), dispatchID.y * SUB + (s / SUB)) + 0.5) * rcpAxis;
		float3 rayDir = SphericalHarmonics::GetUniformSphereSample(sampleCoord.x, sampleCoord.y);
		float3 cubeDir = -rayDir;

		float3 color = EnvTexture.SampleLevel(LinearSampler, cubeDir, 0).xyz;
		float4 validity = ValidityTexture.SampleLevel(PointSampler, cubeDir, 0);
		float v = 0.0;
		uint category = 3;  // 0 captured here, 1 captured elsewhere, 3 never captured, 4 sky
		[branch] if (validity.w < 0.0)
		{
			v = 1.0;  // seen as sky by a capture without sky: the infill is the design answer there (as 53y)
			category = 4;
		}
		else if (validity.w > 0.0)
		{
			const float4 loc = LocalTexture.SampleLevel(PointSampler, cubeDir, 0);
			color = Color::IrradianceToGamma(max(loc.rgb, 0.0));
			const float moved = length(AnchorNow - validity.xyz);
			v = 1.0 - smoothstep(ParallaxStart, ParallaxEnd, moved / max(loc.a, MinDistance));
			category = moved <= HereRadius ? 0 : 1;
		}
		const float statWeight = v;
		const bool fillLater = validity.w == 0.0 && FillNeverSeen == 0;
		if (fillLater)
			neverMask |= 1u << s;
		color = max(color, 0.0);
		float3 shape = DefaultCubemap.SampleLevel(LinearSampler, cubeDir, 0).xyz;
		const float fallbackWeight = fillLater ? 0.0 : 1.0 - v;

		sh2 sh = SphericalHarmonics::Evaluate(rayDir);
		vR += sh * (v * color.r * shFactor);
		vG += sh * (v * color.g * shFactor);
		vB += sh * (v * color.b * shFactor);
		fR += sh * (fallbackWeight * shape.r * shFactor);
		fG += sh * (fallbackWeight * shape.g * shFactor);
		fB += sh * (fallbackWeight * shape.b * shFactor);
		wSH += sh * (statWeight * shFactor);
		coverage += statWeight;
		logSum += statWeight * log(Color::RGBToLuminance(color) + 1e-4);
		shapeSum += statWeight * Color::RGBToLuminance(shape);
		local[s] = float4(color, statWeight);
	}

	sharedR[groupIndex] = vR;
	sharedG[groupIndex] = vG;
	sharedB[groupIndex] = vB;
	sharedFR[groupIndex] = fR;
	sharedFG[groupIndex] = fG;
	sharedFB[groupIndex] = fB;
	sharedS[groupIndex] = float4(coverage, logSum, shapeSum, 0.0);
	GroupMemoryBarrierWithGroupSync();

	[unroll] for (uint stride = TOTAL_SAMPLES / 2; stride > 0; stride >>= 1) {
		if (groupIndex < stride) {
			sharedR[groupIndex] += sharedR[groupIndex + stride];
			sharedG[groupIndex] += sharedG[groupIndex + stride];
			sharedB[groupIndex] += sharedB[groupIndex + stride];
			sharedFR[groupIndex] += sharedFR[groupIndex + stride];
			sharedFG[groupIndex] += sharedFG[groupIndex + stride];
			sharedFB[groupIndex] += sharedFB[groupIndex + stride];
			sharedS[groupIndex] += sharedS[groupIndex + stride];
		}
		GroupMemoryBarrierWithGroupSync();
	}

	const float4 totals = sharedS[0];  // coverage, log sum, shape sum
	const sh2 validR = sharedR[0], validG = sharedG[0], validB = sharedB[0];
	GroupMemoryBarrierWithGroupSync();

	sharedS[groupIndex] = wSH;
	GroupMemoryBarrierWithGroupSync();
	[unroll] for (uint strideW = TOTAL_SAMPLES / 2; strideW > 0; strideW >>= 1) {
		if (groupIndex < strideW)
			sharedS[groupIndex] += sharedS[groupIndex + strideW];
		GroupMemoryBarrierWithGroupSync();
	}
	const sh2 validW = sharedS[0];
	GroupMemoryBarrierWithGroupSync();

	// The valid texels' level: their mean colour, each sample clamped to LevelClamp x the log-average (the key) first (as 53y).
	const float key = totals.x > 0.0 ? exp(totals.y / totals.x) : 0.0;
	float3 level = 0.0;
	[unroll] for (uint k = 0; k < SUBS; k++) {
		const float luminance = Color::RGBToLuminance(local[k].rgb);
		const float clampScale = luminance > LevelClamp * key ? LevelClamp * key / luminance : 1.0;
		level += local[k].a * local[k].rgb * clampScale;
	}
	sharedS[groupIndex] = float4(level, 0.0);
	GroupMemoryBarrierWithGroupSync();
	[unroll] for (uint stride2 = TOTAL_SAMPLES / 2; stride2 > 0; stride2 >>= 1) {
		if (groupIndex < stride2)
			sharedS[groupIndex] += sharedS[groupIndex + stride2];
		GroupMemoryBarrierWithGroupSync();
	}

	// Never-captured directions: the infill's luminance, the valid texels' colour around the direction (normalized convolution, see above).
	const float totalSamples = (float)(TOTAL_SAMPLES * SUBS);
	const bool canFill = totals.x / totalSamples >= 0.02;  // enough valid sphere to say what colour "here" is; else the infill as is
	const sh2 kernel = float4(1.0, 1.0 / 3.0, 1.0 / 3.0, 1.0 / 3.0);
	const sh2 kernelW = kernel * validW, kernelR = kernel * validR, kernelG = kernel * validG, kernelB = kernel * validB;
	sh2 nR = 0, nG = 0, nB = 0;
	[branch] if (neverMask != 0)
	{
		[unroll] for (uint n = 0; n < SUBS; n++) {
			[branch] if ((neverMask >> n) & 1u)
			{
				float2 sampleCoord = (float2(dispatchID.x * SUB + (n % SUB), dispatchID.y * SUB + (n / SUB)) + 0.5) * rcpAxis;
				float3 rayDir = SphericalHarmonics::GetUniformSphereSample(sampleCoord.x, sampleCoord.y);
				sh2 sh = SphericalHarmonics::Evaluate(rayDir);
				float3 fill = local[n].rgb;
				const float den = dot(kernelW, sh);
				[flatten] if (canFill && den > 1e-6)
				{
					const float3 chroma = max(float3(dot(kernelR, sh), dot(kernelG, sh), dot(kernelB, sh)) / den, 0.0);
					const float chromaLuminance = Color::RGBToLuminance(chroma);
					if (chromaLuminance > 1e-6)
						fill = chroma * (Color::RGBToLuminance(fill) / chromaLuminance);
				}
				nR += sh * (fill.r * shFactor);
				nG += sh * (fill.g * shFactor);
				nB += sh * (fill.b * shFactor);
			}
		}
	}
	sharedR[groupIndex] = nR;
	sharedG[groupIndex] = nG;
	sharedB[groupIndex] = nB;
	GroupMemoryBarrierWithGroupSync();
	[unroll] for (uint stride3 = TOTAL_SAMPLES / 2; stride3 > 0; stride3 >>= 1) {
		if (groupIndex < stride3) {
			sharedR[groupIndex] += sharedR[groupIndex + stride3];
			sharedG[groupIndex] += sharedG[groupIndex + stride3];
			sharedB[groupIndex] += sharedB[groupIndex + stride3];
		}
		GroupMemoryBarrierWithGroupSync();
	}

#	if defined(IBL_FOLLOW_DEBUG)
	float3 debugScale = 0.0;
	float4 debugLevel = 0.0;
	float4 debugOutput = 0.0;
	float debugCoverage = 0.0;
#	endif
	if (groupIndex == 0) {
		const uint base = ProbeIndex * 8;
		float4 levelHistory = History[base + 3];  // rgb, valid
		float4 misc = History[base + 4];          // x shape mean, y output valid
		if (ResetHistory != 0) {
			levelHistory.w = 0.0;
			misc.x = 0.0;
		}
		const float coverageShare = totals.x / totalSamples;
		const float3 levelNow = totals.x > 0.0 ? sharedS[0].rgb / totals.x : 0.0;
		bool snap = false;
		if (levelHistory.w < 0.5) {
			if (coverageShare > 0.02) {
				levelHistory = float4(levelNow, 1.0);
				snap = true;
			}
		} else if (totals.x > 0.0) {
			levelHistory.rgb += (levelNow - levelHistory.rgb) * (LevelAlpha * saturate(coverageShare / CoverageFull));
		}

		sh2 outR = History[base + 0], outG = History[base + 1], outB = History[base + 2];
		if (levelHistory.w > 0.5) {
			if (totals.x > 0.0) {
				const float shapeMean = max(totals.z / totals.x, 1e-3);
				misc.x = misc.x > 0.0 ? lerp(misc.x, shapeMean, 0.2) : shapeMean;
			}
			const float3 fallbackScale = levelHistory.rgb / max(misc.x, 1e-3);
			const sh2 newR = validR + sharedR[0] + sharedFR[0] * fallbackScale.r;
			const sh2 newG = validG + sharedG[0] + sharedFG[0] * fallbackScale.g;
			const sh2 newB = validB + sharedB[0] + sharedFB[0] * fallbackScale.b;
			if (snap || misc.y < 0.5) {
				outR = newR;
				outG = newG;
				outB = newB;
			} else {
				outR = lerp(outR, newR, OutputAlpha);
				outG = lerp(outG, newG, OutputAlpha);
				outB = lerp(outB, newB, OutputAlpha);
			}
			misc.y = 1.0;
			History[base + 0] = outR;
			History[base + 1] = outG;
			History[base + 2] = outB;
#	if defined(IBL_FOLLOW_DEBUG)
			debugScale = fallbackScale;
#	endif
		}
		// else: nothing valid since the reset yet; the previous output is held (zero before the first one).
		History[base + 3] = levelHistory;
		History[base + 4] = misc;
		IBLTexture[int2(0, 0)] = outR;
		IBLTexture[int2(1, 0)] = outG;
		IBLTexture[int2(2, 0)] = outB;
#	if defined(IBL_FOLLOW_DEBUG)
		debugLevel = levelHistory;
		debugOutput = float4(outR.x, outG.x, outB.x, misc.y) * float4(0.28209479177387814347403972578039.xxx, 1.0);  // L0 x Y00 = mean radiance
		debugCoverage = coverageShare;
#	endif
	}

#	if defined(IBL_FOLLOW_DEBUG)
	// Readout (Image Based Lighting > Diagnostics, F12, F7): this frame's integrand split by source and by direction group, mean radiance.
	// A second pass over this thread's samples (the same classification as above, re-sampled) keeps the main loop's registers as they are.
	const float meanWeight = rcpAxis * rcpAxis;  // 1 / sample count
	float3 dFresh = 0, dElse = 0, dNever = 0, dSky = 0;  // direct parts
	float3 dStaleShape = 0, dNeverShape = 0;             // fallback parts, before x level / shape mean
	float3 gV0 = 0, gV1 = 0, gV2 = 0, gF0 = 0, gF1 = 0, gF2 = 0;
	for (uint d = 0; d < SUBS; d++) {
		float2 sampleCoord = (float2(dispatchID.x * SUB + (d % SUB), dispatchID.y * SUB + (d / SUB)) + 0.5) * rcpAxis;
		float3 rayDir = SphericalHarmonics::GetUniformSphereSample(sampleCoord.x, sampleCoord.y);
		float3 cubeDir = -rayDir;
		float3 color = EnvTexture.SampleLevel(LinearSampler, cubeDir, 0).xyz;
		float4 validity = ValidityTexture.SampleLevel(PointSampler, cubeDir, 0);
		float v = 0.0;
		uint category = 3;
		[branch] if (validity.w < 0.0)
		{
			v = 1.0;
			category = 4;
		}
		else if (validity.w > 0.0)
		{
			const float4 loc = LocalTexture.SampleLevel(PointSampler, cubeDir, 0);
			color = Color::IrradianceToGamma(max(loc.rgb, 0.0));
			const float moved = length(AnchorNow - validity.xyz);
			v = 1.0 - smoothstep(ParallaxStart, ParallaxEnd, moved / max(loc.a, MinDistance));
			category = moved <= HereRadius ? 0 : 1;
		}
		color = max(color, 0.0);
		const bool fillLater = validity.w == 0.0 && FillNeverSeen == 0;
		const float3 shape = DefaultCubemap.SampleLevel(LinearSampler, cubeDir, 0).xyz;
		float3 direct = v * color * meanWeight;
		const float3 fallback = (fillLater ? 0.0 : 1.0 - v) * shape * meanWeight;
		if (fillLater) {
			const sh2 sh = SphericalHarmonics::Evaluate(rayDir);
			float3 fill = color;
			const float den = dot(kernelW, sh);
			if (canFill && den > 1e-6) {
				const float3 chroma = max(float3(dot(kernelR, sh), dot(kernelG, sh), dot(kernelB, sh)) / den, 0.0);
				const float chromaLuminance = Color::RGBToLuminance(chroma);
				if (chromaLuminance > 1e-6)
					fill = chroma * (Color::RGBToLuminance(fill) / chromaLuminance);
			}
			direct = fill * meanWeight;
			dNever += direct;
		}
		if (category == 0)
			dFresh += direct;
		else if (category == 1)
			dElse += direct;
		else if (category == 4)
			dSky += direct;
		if (category <= 1)
			dStaleShape += fallback;
		else if (category == 3)
			dNeverShape += fallback;
		FollowGroupAdd(cubeDir, direct, fallback, gV0, gV1, gV2, gF0, gF1, gF2);
	}
	GroupMemoryBarrierWithGroupSync();
	sharedR[groupIndex] = float4(dFresh, 0.0);
	sharedG[groupIndex] = float4(dElse, 0.0);
	sharedB[groupIndex] = float4(dNever, 0.0);
	sharedFR[groupIndex] = float4(dSky, 0.0);
	sharedFG[groupIndex] = float4(dStaleShape, 0.0);
	sharedFB[groupIndex] = float4(dNeverShape, 0.0);
	GroupMemoryBarrierWithGroupSync();
	[unroll] for (uint stride4 = TOTAL_SAMPLES / 2; stride4 > 0; stride4 >>= 1) {
		if (groupIndex < stride4) {
			sharedR[groupIndex] += sharedR[groupIndex + stride4];
			sharedG[groupIndex] += sharedG[groupIndex + stride4];
			sharedB[groupIndex] += sharedB[groupIndex + stride4];
			sharedFR[groupIndex] += sharedFR[groupIndex + stride4];
			sharedFG[groupIndex] += sharedFG[groupIndex + stride4];
			sharedFB[groupIndex] += sharedFB[groupIndex + stride4];
		}
		GroupMemoryBarrierWithGroupSync();
	}
	const float3 sFresh = sharedR[0].rgb, sElse = sharedG[0].rgb, sNever = sharedB[0].rgb, sSky = sharedFR[0].rgb;
	const float3 sStaleShape = sharedFG[0].rgb, sNeverShape = sharedFB[0].rgb;
	GroupMemoryBarrierWithGroupSync();
	sharedR[groupIndex] = float4(gV0, 0.0);
	sharedG[groupIndex] = float4(gV1, 0.0);
	sharedB[groupIndex] = float4(gV2, 0.0);
	sharedFR[groupIndex] = float4(gF0, 0.0);
	sharedFG[groupIndex] = float4(gF1, 0.0);
	sharedFB[groupIndex] = float4(gF2, 0.0);
	GroupMemoryBarrierWithGroupSync();
	[unroll] for (uint stride5 = TOTAL_SAMPLES / 2; stride5 > 0; stride5 >>= 1) {
		if (groupIndex < stride5) {
			sharedR[groupIndex] += sharedR[groupIndex + stride5];
			sharedG[groupIndex] += sharedG[groupIndex + stride5];
			sharedB[groupIndex] += sharedB[groupIndex + stride5];
			sharedFR[groupIndex] += sharedFR[groupIndex + stride5];
			sharedFG[groupIndex] += sharedFG[groupIndex + stride5];
			sharedFB[groupIndex] += sharedFB[groupIndex + stride5];
		}
		GroupMemoryBarrierWithGroupSync();
	}
	if (groupIndex == 0) {
		const uint b = ProbeIndex * 16;
		const float3 stale = sStaleShape * debugScale;
		const float3 never = sNever + sNeverShape * debugScale;
		Stats[b + 0] = float4(sFresh + sElse + sSky + stale + never, debugCoverage);  // the integrand's mean radiance, valid share of the sphere
		Stats[b + 1] = float4(sFresh, 0.0);                                         // captured here (within HereRadius)
		Stats[b + 2] = float4(sElse, 0.0);                                          // captured elsewhere, still valid (parallax)
		Stats[b + 3] = float4(stale, 0.0);                                          // stale: level x default-cube shape
		Stats[b + 4] = float4(never, (float)FillNeverSeen);                         // never captured (convolution fill, or the fallback)
		Stats[b + 5] = float4(sSky, 0.0);                                           // seen as sky (infill)
		Stats[b + 6] = float4(sharedR[0].rgb + sharedFR[0].rgb * debugScale, 0.0);  // up
		Stats[b + 7] = float4(sharedG[0].rgb + sharedFG[0].rgb * debugScale, 0.0);  // down
		Stats[b + 8] = float4(sharedB[0].rgb + sharedFB[0].rgb * debugScale, 0.0);  // horizontal
		Stats[b + 9] = debugLevel;                                                  // level rgb, valid
		Stats[b + 10] = debugOutput;                                                // the smoothed output: L0 mean radiance, valid
		Stats[b + 11] = float4((float)ResetHistory, 0.0, 0.0, 1.0);                 // w = written
	}
#	endif
}
#endif
