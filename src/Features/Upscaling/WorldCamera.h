#pragma once

#include "Globals.h"

// (54o, official #3060 / open-shaders#1143; user contract "世界相机单一来源" 2026-12-19) The ONE place the world camera is read.
// Every consumer of the world camera's position, orientation, projection, view data or last-frame view takes it from GetWorldCamera():
// DLSS SR / RR / DLSS-G, FSR, motion blur, depth of field, Ray Tracing (incl. its scene / character / wind ranges), Light Limit Fix, NRD,
// SSGI, SSS, SSRT, Screen Space and Volumetric Shadows, fog, skin, skylighting, dynamic cubemaps, grass collision / culling, water reflections,
// the light registry / census, Batch 39 culling and the frame trace.
//
// Why: frameBufferCached holds whichever camera uploaded PerFrame last (a shadow cascade, the first-person, a screen-space or menu camera),
// and the engine's shadow state follows the camera being set up at the moment; neither is "the world camera" by itself (official #3060).
//
// Where the world camera comes from (switch "World Camera" on, the default):
//  - orientation, projection, position, view data: the engine camera table's entry for the world root camera (SE/AE; the jittered entry,
//    else the unjittered one);
//  - the PerFrame copy (`frameBuffer`, the constant buffer every shader reads as FrameBuffer::): this frame's last PerFrame upload whose
//    contents ARE that camera. Every PerFrame upload is checked against the table at the moment it is made (Globals.cpp CacheFramebuffer ->
//    NotePerFrameUpload): view rotation, unjittered projection and PosAdjust, so a shadow-cascade or first-person upload is never accepted.
//  - every matched upload is valid only in the frame it was matched in; with no match yet this frame (start of the frame, shadow maps,
//    early prepasses) the PerFrame-equivalent built from the table entry (BuildFromTable, rebuilt whenever the entry's bytes change); every
//    field of one WorldCamera is derived from one snapshot of the entry taken at the call. PerFrame as it is only without any table
//    (VR, no world root camera): frameBufferVerified = false, counted.
//    Status line and log: matched uploads per frame (0 in play would mean the check never matches);
//  - last frame's view (previousViewInverse): the matched upload of exactly the frame before, else that frame's table snapshot (history).
// Switch off ("Frame Buffer (old)", F11 > Display > Upscaling > Advanced > Camera (A/B)): every field is what its consumers read before 54o
// (PerFrame as it is, the shadow state's eye position / view data, the root camera node), and singleSource = false tells the few consumers
// with a local pre-54o read (depth of field's camera node, SSGI's own last-frame view) to keep it.
namespace UpscalingCamera
{
	/// Where GetWorldCamera's orientation / projection / position came from.
	enum class Source : std::uint8_t
	{
		kCameraTable,       ///< the engine camera table's world root camera entry
		kWorldSnapshot,     ///< a PerFrame upload identified as the world camera (a copy)
		kFrameBufferCached  ///< PerFrame as it is now
	};

	/// The world camera. Matrices in row-vector (DirectXMath) convention.
	#pragma warning(push)
	#pragma warning(disable: 4324)  // ViewData is alignas(16): the padding is intended
	struct WorldCamera
	{
		bool singleSource = false;  ///< the switch: true = the world camera above, false = the pre-54o reads
		DirectX::SimpleMath::Matrix view;
		DirectX::SimpleMath::Matrix viewInverse;
		DirectX::SimpleMath::Matrix projectionUnjittered;
		DirectX::SimpleMath::Vector3 posAdjust;  ///< the camera's world position (PerFrame's CameraPosAdjust)
		Source source = Source::kFrameBufferCached;
		/// The world camera's full PerFrame copy (constant buffer layout, as FrameBuffer:: in HLSL). Never null.
		const globals::FrameBufferCache* frameBuffer = nullptr;
		Source frameBufferSource = Source::kFrameBufferCached;  ///< kWorldSnapshot (a matched copy) or kFrameBufferCached (PerFrame as it is)
		bool frameBufferVerified = false;                       ///< frameBuffer was checked to be the world camera (off: false)
		/// The engine's view data of the world camera (on: the table entry; off: the shadow state's, Util::GetCameraData).
		RE::BSGraphics::ViewData viewData{};
		/// The eye position (on: posAdjust; off: the shadow state's, Util::GetEyePosition).
		RE::NiPoint3 eyePosition{};
		/// The average of the eyes (VR: both; otherwise the eye) (on: posAdjust, VR without a table: PerFrame's two eyes; off: Util::GetAverageEyePosition).
		RE::NiPoint3 averageEyePosition{};
		/// Vertical field of view, radians (on: from projectionUnjittered; off: Util::GetVerticalFOVRad, the game's FOV setting).
		float verticalFovRad = 0.0f;
		/// The world root camera object (both): its frustum for culling. Its position: rootPosition.
		RE::NiCamera* rootCamera = nullptr;
		/// The world root camera's position (on: posAdjust; off: rootCamera->world.translate).
		RE::NiPoint3 rootPosition{};
		/// Last frame's world view inverse (on only; previousValid false when unknown: no matched upload last frame).
		DirectX::SimpleMath::Matrix previousViewInverse;
		bool previousValid = false;
		/// (V2 M2/M3) The frame record, kept with the camera (both switch positions; NoteFrameRecord): the player's world position in this
		/// frame and in the frame before (the frames whose cameras give this frame's and last frame's matrices: the last record of each frame,
		/// written during that frame's rendering), and this rendered frame's real time step. The one source of both for motion blur.
		RE::NiPoint3 playerPosition{};
		RE::NiPoint3 previousPlayerPosition{};
		bool playerValid = false;  ///< both positions known and the previous one is from exactly the frame before
		/// Real seconds since the previous rendered frame: the engine's BSTimer::realTimeDelta of this frame (wall-clock time, not game time:
		/// no time scale, not 0 while paused; frame generation's inserted frames are not engine frames). 0 when unknown.
		float realFrameSeconds = 0.0f;
	};
	#pragma warning(pop)

	/// (54o) The only world-camera read. Render thread. a_eyeIndex: VR eye (the table is not read in VR).
	[[nodiscard]] WorldCamera GetWorldCamera(std::uint32_t a_eyeIndex = 0);

	/// (54o) The #3060 diagnostic (Streamline's status line): the pre-54o read, PerFrame as it is at the moment of the call, against a_world.
	struct LegacyReadCheck
	{
		bool compared = false;  ///< false when a_world itself is PerFrame as it is
		float posDelta = 0.0f;  ///< game units
		float angleDeg = 0.0f;  ///< between the forward axes
		bool projectionDiffers = false;
	};
	[[nodiscard]] LegacyReadCheck CheckLegacyRead(const WorldCamera& a_world);

	/// (54o) Globals.cpp CacheFramebuffer, after every PerFrame upload: keeps the upload if it is the world camera.
	void NotePerFrameUpload();

	/// (54r F5) THE projection of every reconstruction from the depth buffer: the PerFrame constants the engine uploaded while it drew the depth
	/// prepass (the last upload inside Main_RenderDepth: the depth the trace reads was written with exactly these bytes), never chosen by the
	/// world camera's tolerance (IsCamera's 1e-3: a projection a few parts in a million off passes it, and the depth reconstructed with it lies
	/// off by about r^2 1.3e-7). Uploads after the prepass never replace it. The prepass viewport's depth range, when it is not 0 to 1, is
	/// folded into the copy's projection matrices here (nowhere else). A frame without a prepass upload: the world camera's (counted, logged).
	/// Position, view and the other world-camera uses stay GetWorldCamera's (only reconstruction and its paired forward projection read this).
	struct DepthCamera
	{
		const globals::FrameBufferCache* frameBuffer = nullptr;  ///< never null: the prepass copy, or the world camera's (fromPrepass false)
		bool fromPrepass = false;
		float minDepth = 0.0f, maxDepth = 1.0f;  ///< the prepass viewport's depth range (already folded into frameBuffer's matrices)
	};
	[[nodiscard]] DepthCamera GetDepthCamera();
	/// (54r F5) Counts: frames whose reconstruction took the prepass upload, frames that fell back to the world camera (session totals).
	struct DepthCameraStats
	{
		std::uint64_t prepassFrames = 0, fallbackFrames = 0;
		float minDepth = 0.0f, maxDepth = 1.0f;
	};
	[[nodiscard]] DepthCameraStats GetDepthCameraStats();

	/// (54o) Status: PerFrame uploads identified as the world camera, and GetWorldCamera calls that had none to hand out (session totals).
	struct UploadStats
	{
		std::uint64_t matched = 0;
		std::uint64_t unverifiedReads = 0;   ///< reads with no table (VR): PerFrame as it is
		std::uint64_t tableBuiltReads = 0;   ///< reads before this frame's first matched upload: the table-built constants
		std::uint32_t matchedLastFrame = 0;  ///< matched PerFrame uploads in the last completed frame (0 in play = the check never matches)
		std::uint32_t framesWithoutMatch = 0;  ///< consecutive frames with the table entry present and no match
	};
	[[nodiscard]] UploadStats GetUploadStats();
}
