/**
 * Motion Blur - Horizontal Reduction Pass (Pass 1a of 3)
 * 
 * Performs horizontal reduction from [width x height] to [grid x height]
 * Each thread processes a horizontal strip of input pixels
 * First stage of the separable approach for maximum velocity calculation
 *
 * (54p) Width and height are the output's (the grid covers the screen); each output strip reads the render texels under it through
 * motionblur_renderspace.hlsli (with DLSS / FSR below render scale 1 the vectors fill only the top-left render rectangle of the
 * texture). At render scale 1 it reads exactly the texels it read before.
 */

#include "PostProcessing/MotionBlur/motionblur_renderspace.hlsli"
#include "PostProcessing/common.hlsli"

// Textures
Texture2D<float4> TexVelocity : register(t0);        // Motion vectors (render space)
RWTexture2D<float4> RWTexHorizontal : register(u0);  // [20 x height] output

// Constants
cbuffer MotionBlurCB : register(b0)
{
	float g_VelocityScale;  // Velocity multiplier
}

// Fixed parameters
static const uint GRID_SIZE = 20;  // Fixed grid size

// Process horizontal strips
[numthreads(8, 8, 1)] void main(uint3 DTid : SV_DispatchThreadID) {
	// Get dimensions and check bounds (54p: output pixels)
	const uint2 dimensions = (uint2)RSOutputSize;

	if (DTid.y >= dimensions.y)
		return;

	uint2 horizontalDimensions;
	RWTexHorizontal.GetDimensions(horizontalDimensions.x, horizontalDimensions.y);

	if (DTid.x >= horizontalDimensions.x)
		return;

	// Calculate horizontal range to process
	uint xTileSize = (dimensions.x + GRID_SIZE - 1) / GRID_SIZE;
	uint xStart = DTid.x * xTileSize;
	uint xEnd = min(xStart + xTileSize, dimensions.x);
	// (54p) the render texels under the strip; an empty strip stays empty
	uint2 r0, r1;
	MBRenderTexelsOfOutputRange(float2(xStart, DTid.y), float2(xEnd, DTid.y + 1), r0, r1);
	if (xStart >= xEnd)
		r1.x = r0.x;
	const uint renderRow = MBRenderTexelOfOutputPixel(uint2(0, DTid.y)).y;

	// Track maximum velocity
	float maxVelocityMagnitude = 0.0f;
	float2 maxVelocity = float2(0.0f, 0.0f);

	// Process horizontal strip
	for (uint x = r0.x; x < r1.x; x++) {
		// Get velocity from motion vector buffer
		float2 velocity = MBLoad(TexVelocity, uint2(x, renderRow)).xy;

		// Apply velocity scale
		velocity *= g_VelocityScale;

		// Keep largest velocity
		float velocityMagnitude = length(velocity);
		if (velocityMagnitude > maxVelocityMagnitude) {
			maxVelocityMagnitude = velocityMagnitude;
			maxVelocity = velocity;
		}
	}

	// Encode velocity for output
	// R: normalized x direction mapped to 0..1
	// G: normalized y direction mapped to 0..1
	// B: velocity magnitude scaled to 0..1
	float2 normalizedDir = maxVelocityMagnitude > 0.001f ? normalize(maxVelocity) : float2(0.0f, 0.0f);
	float encodedMagnitude = saturate(maxVelocityMagnitude * 0.05f);

	// Create output color
	float4 outputColor = float4(
		normalizedDir.x * 0.5f + 0.5f,
		normalizedDir.y * 0.5f + 0.5f,
		encodedMagnitude,
		1.0f);

	// Write to horizontal pass texture
	RWTexHorizontal[uint2(DTid.x, DTid.y)] = outputColor;
}