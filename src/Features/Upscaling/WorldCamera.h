#pragma once

#include "Globals.h"

// (54o, official #3060 / open-shaders#1143; user contract "世界相机单一来源" 2026-12-19) The ONE place the world camera is read.
// DLSS SR / RR / DLSS-G, FSR, motion blur, Ray Tracing, Light Limit Fix, NRD, Screen Space Shadows, Volumetric Shadows, fog, skin and
// the light registry / census all take the world camera from GetWorldCamera() and from nowhere else.
//
// Why a single entry: frameBufferCached holds whichever camera uploaded PerFrame last, which by the time a consumer runs can be the
// first-person, a screen-space or a menu camera (official #3060: DLSS-G got (0,0,1) cameras; distant terrain jumped while walking).
//
// What it returns (one decision, made in WorldCamera.cpp):
//  - the world camera's PerFrame copy (`frameBuffer`, the constant buffer layout every shader reads as FrameBuffer::): this frame's copy
//    taken right after the world batches drew (Deferred.cpp, Main_RenderWorld_BlendedDecals); during this frame's world pass before that
//    point, PerFrame as it is (the world camera's, the same value every consumer read before 54o); between Present and the next world pass,
//    last frame's copy;
//  - view / viewInverse / projectionUnjittered / posAdjust for SDKs that take a camera (Streamline, FidelityFX): the engine camera table's
//    world root camera entry (SE/AE; the jittered entry, else the unjittered one), else the same values from `frameBuffer`.
// Consumers whose results meet shaders that read PerFrame (motion vectors, reprojection, clusters) use `frameBuffer`: it is the copy the
// GPU drew this world camera with.
//
// "World Camera: Single Source" off (F11 > Display > Upscaling > Advanced > Camera (A/B)): every field comes from frameBufferCached at the
// moment of the call, exactly what each consumer read before 54o.
namespace UpscalingCamera
{
	/// Where GetWorldCamera's view / projection / position came from.
	enum class Source : std::uint8_t
	{
		kCameraTable,       ///< the engine camera table's world root camera entry
		kWorldSnapshot,     ///< the world PerFrame copy taken right after the world batches drew (this frame's, or last frame's after Present)
		kFrameBufferCached  ///< PerFrame as it is now (inside the world pass; or the switch is off; or no world was drawn recently)
	};

	/// The world camera. Matrices in row-vector (DirectXMath) convention.
	struct WorldCamera
	{
		DirectX::SimpleMath::Matrix view;
		DirectX::SimpleMath::Matrix viewInverse;
		DirectX::SimpleMath::Matrix projectionUnjittered;
		DirectX::SimpleMath::Vector3 posAdjust;
		Source source = Source::kFrameBufferCached;
		/// The world camera's full PerFrame copy (constant buffer layout, as FrameBuffer:: in HLSL). Never null.
		const globals::FrameBufferCache* frameBuffer = nullptr;
		/// Which copy `frameBuffer` is: kWorldSnapshot (taken after the world batches) or kFrameBufferCached (PerFrame as it is).
		Source frameBufferSource = Source::kFrameBufferCached;
	};

	/// (54o) The only world-camera read. Render thread.
	[[nodiscard]] WorldCamera GetWorldCamera();

	/// (54o) The #3060 diagnostic (Streamline's status line): the pre-54o read, PerFrame as it is at the moment of the call, against a_world.
	struct LegacyReadCheck
	{
		bool compared = false;  ///< false when a_world itself came from PerFrame as it is (nothing independent to compare)
		float posDelta = 0.0f;  ///< game units
		float angleDeg = 0.0f;  ///< between the forward axes
		bool projectionDiffers = false;
	};
	[[nodiscard]] LegacyReadCheck CheckLegacyRead(const WorldCamera& a_world);

	/// (54o) Deferred.cpp: this frame's world pass has begun (Main_RenderShadowMaps).
	void NoteWorldPassStart();
	/// (54o) Deferred.cpp: the world batches just drew; PerFrame holds the world camera. Takes the snapshot.
	void NoteWorldBatchesDrawn();
}
