#include "Common/DummyVSTexCoord.hlsl"
#include "Common/FrameBuffer.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/VR.hlsli"
#include "Common/HistoryReproject.hlsli"  // (stage C) the one same-surface test

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float VL : SV_Target0;
};

#if defined(PSHADER)
SamplerState DepthSampler : register(s0);
SamplerState PreviousFrameSampler : register(s1);
SamplerState VLSampler : register(s2);
SamplerState RepartitionSampler : register(s3);
SamplerState NoiseGradSamplerSampler : register(s4);
SamplerState MotionVectorsSampler : register(s5);
SamplerState PreviousDepthSampler : register(s6);

Texture2D<float4> DepthTex : register(t0);
Texture2D<float4> PreviousFrameTex : register(t1);
Texture3D<float4> VLTex : register(t2);
Texture1D<float4> RepartitionTex : register(t3);
Texture2D<float4> NoiseGradSamplerTex : register(t4);
Texture2D<float4> MotionVectorsTex : register(t5);
Texture2D<float4> PreviousDepthTex : register(t6);

cbuffer PerGeometry : register(b2)
{
	float4 g_IntensityX_TemporalY : packoffset(c0);
};

PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;

	float2 screenPosition = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(input.TexCoord);
	float depth = DepthTex.Sample(DepthSampler, screenPosition).x;

#	ifdef VR
	if (depth < 0.0001) {  // not a valid location
		psout.VL = 0.0;
		return psout;
	}
#	endif
	float repartition = clamp(RepartitionTex.SampleLevel(RepartitionSampler, depth, 0).x, 0, 0.9999);
	float vl = g_IntensityX_TemporalY.x * VLTex.SampleLevel(VLSampler, float3(input.TexCoord, repartition), 0).x;

	// (48n, official CS #3104) Whole-texel per-frame offset into the 8x8 noise tile, so DLSS / TAA resolve the dither.
	float noiseGrad = 0.03125 * NoiseGradSamplerTex.Sample(NoiseGradSamplerSampler, 0.125 * (input.Position.xy + floor(Random::R2Sequence(SharedData::FrameCount) * 8.0))).x;

	float adjustedVl = max(0, noiseGrad + vl - 0.0078125);

	// (stage C) SharedData::Batch39Flags bit 15 (Batch39Engine::ShaderFlag::ViewHistoryReset): the one reset signal of this frame (History Reset: One
	// Signal for All Effects on): no history tap. Never set with the switch off.
	if (0.001 < g_IntensityX_TemporalY.y && (SharedData::Batch39Flags & (1u << 15)) == 0u) {
		float2 motionVector = MotionVectorsTex.Sample(MotionVectorsSampler, screenPosition).xy;
#	ifdef VR
		uint eyeIndex = Stereo::GetEyeIndexFromTexCoord(input.TexCoord);
		float2 previousTexCoord = Stereo::ConvertFromStereoUV(input.TexCoord, eyeIndex);
		previousTexCoord += motionVector;
		bool isValid = previousTexCoord.x >= 0 && previousTexCoord.x < 1 && previousTexCoord.y >= 0 && previousTexCoord.y < 1;
		previousTexCoord = Stereo::ConvertToStereoUV(previousTexCoord, eyeIndex);
#	else
		float2 previousTexCoord = input.TexCoord + motionVector;
		bool isValid = previousTexCoord.x >= 0 && previousTexCoord.x < 1 && previousTexCoord.y >= 0 && previousTexCoord.y < 1;
#	endif
		float2 previousScreenPosition = FrameBuffer::GetPreviousDynamicResolutionAdjustedScreenPosition(previousTexCoord);
		float previousVl = PreviousFrameTex.Sample(PreviousFrameSampler, previousScreenPosition).x;
		float previousDepth = PreviousDepthTex.Sample(PreviousDepthSampler,
#	ifndef VR
												  previousScreenPosition
#	else
												  // In VR with dynamic resolution enabled, there's a bug with the depth stencil.
												  // The depth stencil from ISDepthBufferCopy is actually full size and not scaled.
												  // Thus there's never a need to scale it down.
												  previousTexCoord
#	endif
												  )
		                          .x;

#	ifdef VR
		isValid = isValid && abs(previousDepth) > 0.0001;
#	endif

		float temporalContribution = g_IntensityX_TemporalY.y * HR_Agree(depth - previousDepth, HR_Tolerance(0.0, 0.0, kHRVlHistory), kHRVlHistory);  // (stage C) the one test
		psout.VL = lerp(adjustedVl, previousVl, temporalContribution * isValid);
	} else {
		psout.VL = adjustedVl;
	}

	return psout;
}
#endif
