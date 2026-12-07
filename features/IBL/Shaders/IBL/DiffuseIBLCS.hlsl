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
};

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
// Parallelize computation: 16x16 = 256 threads, one per sample
[numthreads(AXIS_SAMPLE_COUNT, AXIS_SAMPLE_COUNT, 1)]
void main(uint3 dispatchID : SV_DispatchThreadID, uint groupIndex : SV_GroupIndex) {
	// Each thread computes one sample of the spherical integral
	// Note: No bounds check needed since we dispatch exactly AXIS_SAMPLE_COUNT x AXIS_SAMPLE_COUNT threads
	uint az = dispatchID.x;
	uint ze = dispatchID.y;

	// Pre-compute constants for better performance
	const float rcpAxisSampleCount = rcp((float)AXIS_SAMPLE_COUNT);
	const float shFactor = 4.0 * Math::PI * rcpAxisSampleCount * rcpAxisSampleCount;

	// Compute sample direction (offset by 0.5 for center sampling)
	float2 sampleCoord = (float2(az, ze) + 0.5) * rcpAxisSampleCount;
	float3 rayDir = SphericalHarmonics::GetUniformSphereSample(sampleCoord.x, sampleCoord.y);

	// Sample cubemap with optimized direction
	float3 color = EnvTexture.SampleLevel(LinearSampler, -rayDir, 0).xyz;

	// Compute spherical harmonics basis for this direction
	sh2 sh = SphericalHarmonics::Evaluate(rayDir);

	// Scale by integration weight and color contribution
	sh2 contributionR = SphericalHarmonics::Scale(sh, color.r * shFactor);
	sh2 contributionG = SphericalHarmonics::Scale(sh, color.g * shFactor);
	sh2 contributionB = SphericalHarmonics::Scale(sh, color.b * shFactor);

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
#else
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
#endif
