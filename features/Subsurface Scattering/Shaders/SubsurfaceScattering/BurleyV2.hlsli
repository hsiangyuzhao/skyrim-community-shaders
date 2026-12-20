// (batch 38, item 3) Burley normalized diffusion, upgraded. Port of upstream 98ffc7f66 +
// 2f93cb9a1: input is the pre-pass output (linear, albedo removed); the albedo is decoded the
// same way for removal and re-application, so skin no longer darkens under Linear Lighting; only
// skin pixels are written, everything else keeps the original scene colour.
// Kept from our tree (upstream removed it in c9d7c0524): eyeIndex for the view-to-world normals.
// Ours on top: tap offsets converted to DR / per-eye texture UVs and clamped to the rendered
// rectangle, so the scatter width is the same in DLAA and DLSS Quality and in each VR eye.

// Profile helpers, as in Burley.hlsli (copied rather than included: that file's 37c entry point
// would be compiled along and carries a signed/unsigned warning).
#include "Common/GBuffer.hlsli"
#include "Common/Game.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Random.hlsli"
#include "Common/Math.hlsli"
#if defined(HR_ONE_RULE)
#	include "Common/HistoryReproject.hlsli"  // (stage C) the one same-surface test
#endif

// [Per H. Christensen, Brent Burley 2015, "Approximate Reflectance Profiles for Efficient Subsurface Scattering"]
// https://graphics.pixar.com/library/ApproxBSSRDF/paper.pdf
float3 GetBurleyCDF(float3 d, float3 r, float rand)
{
	return 1 - 0.25 * exp(-r / d) - 0.75 * exp(-r / (3 * d)) - rand;
}

float GetBurleyPDF(float r, float l, float s)
{
	float d = l / s;
	float pdf = 0.25 / d * (exp(-r / d) + exp(-r / (3 * d))); // cdf dr
	return max(pdf, 1e-5f);
}

// [Tiantian Xie et al. 2020, "Real-time subsurface scattering with single pass variance-guided adaptive importance sampling"]
// https://thisistian.github.io/publication/spvg_xie_2020_I3D_small.pdf
// Also check https://zero-radiance.github.io/post/sampling-diffusion/
float RadiusApprox(float d, float rand)
{
	// g(ξ) = d((2 − c)ξ − 2)log(1 − ξ)
	// minimal mean squared error when c = 2.5715
	return d * ((2 - 2.5715f) * rand - 2) * log(1 - rand);
}

// (53ag) B3: the radial density of RadiusApprox: 1 / g'(xi), g(xi) = d ((2 - c) xi - 2) log(1 - xi). RadiusApprox only approximates the inverse of the
// Burley CDF; weighting its samples by the exact Burley pdf (GetBurleyPDF) biases the result toward the approximation's shape.
float RadiusApproxPdf(float d, float rand)
{
	const float c = 2.5715f;
	const float x = min(rand, 0.99999f);
	const float dg = d * ((2 - c) * log(1 - x) + (2 - (2 - c) * x) / (1 - x));
	return 1.0f / max(dg, 1e-5f);
}

float3 GetBurleyProfile(float3 l, float3 s, float radius)
{
	// R(d,r) = \frac{e^{-r/d}+e^{-r/(3d)}}{8*pi*d*r}
	float3 d = 1.f / s;
	float3 r = radius / l;
	float3 negRbyD = -r / d;
	return max((exp(negRbyD) + exp(negRbyD / 3.0f)) / (d * l * 8 * Math::PI), 1e-12f);
}

float3 GetScalingFactor(float3 albedo)
{
	// we have three methods for calculating the scaling factor
	// d = l / (1.85 − A + 7|A − 0.8|^3)
	// d = l / (1.9 − A + 3.5(A − 0.8)^2)
	// d = l / (3.5 + 100(A − 0.33)^4)
	// here we choose the third to use diffuse mean free path as parameter.
	float3 value = albedo - 0.33f;
	return 3.5f + 100.f * pow(abs(value), 4);
}

float4 BurleyNormalizedSSV2(uint2 DTid, float2 texCoord, uint eyeIndex, float sssAmount, bool humanProfile, float4 originalSceneColor)
{
	float centerDepth = SharedData::GetScreenDepth(DepthTexture[DTid].x);
	const uint fixes = SSSFixes();  // (53ag)
	const bool fixUnits = (fixes & kSSSFixUnits) != 0u;
	const bool fixProfile = (fixes & kSSSFixProfile) != 0u;
	const bool fixBounds = (fixes & kSSSFixBounds) != 0u;
	if (fixBounds)
		sssAmount = saturate(sssAmount);  // (53ag) port 01e6baa (#3276)

	float4 centerColor = ColorTexture[DTid];
	if (sssAmount == 0 || centerDepth <= 0) {
		return originalSceneColor;
	}

	float4 surfaceAlbedoSample = AlbedoTexture[DTid];
	float3 surfaceAlbedo = SSSDecodeAlbedo(surfaceAlbedoSample.xyz);
	float3 originalIrradiance = centerColor.xyz;

	float4 diffuseMeanFreePath = humanProfile ? MeanFreePathHuman : MeanFreePathBase;
	diffuseMeanFreePath.xyz = float3(max(diffuseMeanFreePath.x, 1e-5f), max(diffuseMeanFreePath.y, 1e-5f), max(diffuseMeanFreePath.z, 1e-5f));
	// (53ag) B3: the per-channel mean free path in mm = colour x distance x amount (linear in the amount), as the centre weight used.
	const float3 mfpFixed = diffuseMeanFreePath.xyz * (max(diffuseMeanFreePath.w, 1e-5f) * sssAmount);
	diffuseMeanFreePath *= sssAmount;

	float dmfpForSampling = diffuseMeanFreePath.w;
	float s = GetScalingFactor(surfaceAlbedoSample.www).x;
	float d = dmfpForSampling / s;
	float3 s3d = GetScalingFactor(surfaceAlbedo.xyz);
	float3 d3d = diffuseMeanFreePath.xyz * dmfpForSampling / s3d;
	[branch] if (fixProfile)
	{
		// (53ag) B3 (Christensen & Burley 2015): d = l / s(A) per channel with the surface albedo A (not the albedo target's alpha); one
		// profile for the taps and the centre; the radius drawn from the widest channel's distribution (d = max d_c), so R_c / pdf stays
		// bounded (each channel's profile falls off no slower than the pdf: its tail is sampled).
		d3d = mfpFixed / s3d;
		d = max(d3d.x, max(d3d.y, d3d.z));
		dmfpForSampling = d;
		s = 1.0;
		diffuseMeanFreePath.xyz = mfpFixed;
	}

	const float3 normalVS = GBuffer::DecodeNormal(NormalTexture[DTid].xy);
	const float3 normalWS = normalize(mul(FrameBuffer::CameraViewInverse[eyeIndex], float4(normalVS, 0)).xyz);

	float3 weightSum = 0.0f;
	float3 colorSum = 0.0f;

	float2 uvScale = (GAME_UNIT_TO_CM * 0.1f * (0.5f / tan(0.5 * radians(SSSS_FOVY)))) / centerDepth;  // Scale in mm, one eye's screen UVs
	if (fixUnits)
		uvScale = ((0.1f / GAME_UNIT_TO_CM) * (0.5f / tan(0.5 * radians(SSSS_FOVY)))) / centerDepth;  // (53ag) B1: mm -> cm -> game units
	uvScale.y *= SSSVerticalScale();  // (53ag) B2
	// Screen UV -> texture UV: dynamic resolution, and in VR each eye is half the buffer wide.
	uvScale *= FrameBuffer::DynamicResolutionParams1.xy;
#if defined(VR)
	uvScale.x *= 0.5;
#endif
	float2 texCoordNonDR = texCoord * FrameBuffer::DynamicResolutionParams2.xy;

	// center sample weight
	float centerRadius = 0.5f * (SharedData::BufferDim.z / uvScale.x + SharedData::BufferDim.w / uvScale.y);
	if (fixProfile)
		centerRadius *= 0.5f;  // (53ag) B3: the centre pixel reaches half a pixel from its centre (the line above is one whole pixel: radii up to a
		                       // pixel landed on the neighbours but were counted as the centre, narrowing the scatter)
	float centerRadiusCDF = GetBurleyCDF(d, centerRadius, 0).x;
	float3 centerWeight = GetBurleyCDF(d3d, centerRadius, 0);

	int3 seed = int3(DTid.xy, 0);
	int seedStart = Random::pcg3d(int3(seed.xy, SharedData::FrameCount)).x;
	// (53ag) port jiayev cf579d611 (#3056): stratified radii on a golden-angle spiral, randomised per pixel and frame.
	const bool stratified = (fixes & kSSSFixStratified) != 0u;
	uint rngState = Random::pcg3d(uint3(DTid.xy, SharedData::FrameCount)).x;
	const float jitter = Random::f1(rngState);
	const float rotation = Random::f1(rngState);
	const uint2 lastPixel = uint2(SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy) - 1;

	[loop] for (int i = 0; i < (int)BurleySamples; ++i)
	{
		seed.z = seedStart++;
		float2 rand = float2(Random::pcg3d(seed).xy) / 4294967296.0f;  // to [0, 1)
		if (stratified)
			rand = float2((i + jitter) / (float)BurleySamples, Random::R1Sequence(i, rotation));

		rand.x = centerRadiusCDF + rand.x * (1.0f - centerRadiusCDF);

		// generate radius & angle for sampling
		float radius = max(RadiusApprox(d, rand.x), 1e-5f);
		float theta = rand.y * 2.0f * Math::PI;

		float pdf = GetBurleyPDF(radius, dmfpForSampling, s);
		if (fixProfile)
			pdf = RadiusApproxPdf(d, rand.x);  // (53ag) B3: the density the radii are really drawn with (the weights match the samples)

		float2 uvOffset = uvScale * radius;
		uvOffset.x *= cos(theta);
		uvOffset.y *= sin(theta);

		float2 sampleUV = texCoord + uvOffset;
		float2 clampedUV = SSSClampToRenderedRegion(sampleUV, texCoordNonDR);
		uint2 samplePixcoord = uint2(clampedUV * SharedData::BufferDim.xy);
		if (fixBounds)
			samplePixcoord = min(samplePixcoord, lastPixel);  // (53ag) port 643c9ea4e (#2978): the clamp's upper edge maps one past the rect
		float maskSample = MaskTexture[samplePixcoord].x;
		bool mask = maskSample > 1e-5f;

		if (!mask)
			continue;

		float3 sampleColor = ColorTexture[samplePixcoord].xyz * (fixProfile ? 1.0 : maskSample);  // (53ag) B3: the mask once (in the weight)
		float sampleDepth = SharedData::GetScreenDepth(DepthTexture[samplePixcoord].x);
		float3 sampleNormalVS = GBuffer::DecodeNormal(NormalTexture[samplePixcoord].xy);
		float3 sampleNormalWS = normalize(mul(FrameBuffer::CameraViewInverse[eyeIndex], float4(sampleNormalVS, 0)).xyz);

		float deltaDepth = (sampleDepth - centerDepth) * 10.f / GAME_UNIT_TO_CM;  // convert to mm
		if (fixUnits)
			deltaDepth = (sampleDepth - centerDepth) * 10.f * GAME_UNIT_TO_CM;  // (53ag) B1: game units -> cm -> mm
		float radiusSampledInMM = sqrt(radius * radius + deltaDepth * deltaDepth);

		float3 diffusionProfile = GetBurleyProfile(diffuseMeanFreePath.xyz, s3d, radiusSampledInMM);
#if defined(HR_ONE_RULE)
		float normalWeight = HR_Weight(0.0, 1.0, sampleNormalWS, normalWS, kHRSssBurleyNormal);  // (stage C) the one same-surface weight (sqrt half-Lambert)
#else
		float normalWeight = sqrt(saturate(dot(sampleNormalWS, normalWS) * 0.5f + 0.5f));
#endif
		float3 sampleWeight = (diffusionProfile / pdf) * normalWeight * maskSample;

		colorSum += sampleWeight * sampleColor;
		weightSum += sampleWeight;
	}

	colorSum *= any(weightSum == 0.0f) ? 0.0f : (1.0f / weightSum);
	colorSum = lerp(colorSum, originalIrradiance, saturate(centerWeight));

	float3 color = SSSApplyAlbedo(colorSum, Color::IrradianceToLinear(originalSceneColor.rgb), surfaceAlbedo, SSS_SCATTER_MODE_POST);
	color = Color::IrradianceToGamma(color);

	return float4(color, originalSceneColor.w);
}
