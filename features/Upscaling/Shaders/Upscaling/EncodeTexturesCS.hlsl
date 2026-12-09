#include "Common/SharedData.hlsli"
#include "Common/GBuffer.hlsli"

cbuffer UpscalingData : register(b0)
{
	float2 TrueSamplingDim;  // BufferDim.xy * ResolutionScale
	uint DlssInternalDilation;  // (54a) Upscaling > Advanced > Motion Vectors (A/B): 1 = the engine's vectors as they are (DLSS dilates them itself)
	float pad0;
};

Texture2D<float2> TAAMask : register(t0);
Texture2D<float4> NormalsWaterMask : register(t1);
Texture2D<float2> MotionVectorMask : register(t2);
Texture2D<float> DepthMask : register(t3);
#if defined(DLSS)
Texture2D<float3> NormalRoughness : register(t4);
#endif

RWTexture2D<float> ReactiveMask : register(u0);
RWTexture2D<float> TransparencyCompositionMask : register(u1);
RWTexture2D<float2> MotionVectorOutput : register(u2);
#if defined(DLSS)
RWTexture2D<float4> PackedNormal : register(u3);
#endif

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	// Early exit if dispatch thread is outside true sampling dimensions
	if (any(dispatchID.xy >= uint2(TrueSamplingDim)))
		return;

	float2 taaMask = TAAMask[dispatchID.xy];
	float transparencyCompositionMask = NormalsWaterMask[dispatchID.xy].z;

#if defined(DLSS)
	float depth = DepthMask[dispatchID.xy];
	float nearFactor = smoothstep(4096.0 * 2.5, 0.0, SharedData::GetScreenDepth(depth));

	// Find longest motion vector in 5x5 neighborhood
	float2 motionVector = MotionVectorMask[dispatchID.xy];
	float2 longestMotionVector = motionVector;
	float maxMotionLengthSq = dot(motionVector, motionVector);

	float3 normalGlossiness = NormalRoughness[dispatchID.xy];
    float3 normal = GBuffer::DecodeNormal(normalGlossiness.xy);
    float roughness = 1.0f - normalGlossiness.z;
	PackedNormal[dispatchID.xy] = float4(normalize(normal), roughness);

	// (54a) "DLSS Internal Dilation (new)": DLSS dilates render-resolution vectors itself (DLSS SR programming guide 3.6.2), so
	// the engine's vector goes through and the "longer and closer" pick below is skipped. Old: unchanged.
	[branch] if (DlssInternalDilation != 0) {
		MotionVectorOutput[dispatchID.xy] = motionVector;
	} else {
	[unroll]
	for (int y = -2; y <= 2; y++) {
		[unroll]
		for (int x = -2; x <= 2; x++) {
			int2 samplePos = int2(dispatchID.xy) + int2(x, y);

			// Skip samples outside true sampling dimensions
			if (any(samplePos < 0) || any(samplePos >= int2(TrueSamplingDim)))
				continue;

			float neighborDepth = DepthMask[samplePos];

			// Take neighbor if it's longer AND closer
			if (neighborDepth < depth){
				float2 neighborMotionVector = MotionVectorMask[samplePos];

				// Square motion vector for length
				float motionLengthSq = dot(neighborMotionVector, neighborMotionVector);

				if (motionLengthSq > maxMotionLengthSq){
					maxMotionLengthSq = motionLengthSq;
					longestMotionVector = neighborMotionVector;
				}
			}
		}
	}

	MotionVectorOutput[dispatchID.xy] = lerp(longestMotionVector, motionVector, nearFactor);
	}
#endif

	float reactiveMask = taaMask.x * 0.1 + taaMask.y;
	ReactiveMask[dispatchID.xy] = reactiveMask;

	TransparencyCompositionMask[dispatchID.xy] = transparencyCompositionMask;
}