#include "WorldCamera.h"

#include "Features/Upscaling.h"
#include "State.h"

// (54o) See WorldCamera.h. The snapshot, the world-pass marker and the camera-table read live here and nowhere else.
namespace UpscalingCamera
{
	namespace
	{
		globals::FrameBufferCache g_snapshot{};      // the world PerFrame right after the world batches drew
		std::uint32_t g_snapshotFrame = UINT32_MAX;  // State::frameCount when it was taken
		std::uint32_t g_worldPassFrame = UINT32_MAX;  // State::frameCount when this frame's world pass began

		// Flat (SE/AE) layout of a BSGraphics::State::cameraDataCacheA entry; the ALL build of CommonLib compiles these fields out.
		// VR stores BSTArrays here instead, so the table read is SE/AE only.
		struct CameraStateEntry
		{
			RE::NiCamera* referenceCamera;
			std::uint64_t pad08;
			RE::BSGraphics::ViewData viewData;
			RE::NiPoint3 posAdjust;
			RE::NiPoint3 currentPosAdjust;
			RE::NiPoint3 previousPosAdjust;
			bool useJitter;
			std::uint32_t numData;
			std::uint32_t pad28C;
		};
		static_assert(offsetof(CameraStateEntry, viewData) == 0x10);
		static_assert(offsetof(CameraStateEntry, posAdjust) == 0x260);
		static_assert(offsetof(CameraStateEntry, previousPosAdjust) == 0x278);
		static_assert(sizeof(CameraStateEntry) == 0x290);

		/// The engine camera table keys entries on (camera, useJitter): the jittered entry the scene draws with, else the unjittered one.
		bool ReadCameraTable(WorldCamera& a_out)
		{
			if (REL::Module::IsVR())
				return false;
			const auto* camera = RE::Main::WorldRootCamera();
			if (!camera || !globals::game::graphicsState)
				return false;
			const auto& table = globals::game::graphicsState->GetRuntimeData().cameraDataCacheA;
			const auto* entries = reinterpret_cast<const CameraStateEntry*>(table.data());
			if (!entries)
				return false;
			const CameraStateEntry* match = nullptr;
			for (std::uint32_t i = 0; i < table.size(); ++i) {
				const auto& entry = entries[i];
				if (entry.referenceCamera != camera)
					continue;
				match = &entry;
				if (entry.useJitter)
					break;
			}
			if (!match)
				return false;
			// Row-vector matrices: viewProj = view * proj, so proj = view^-1 * viewProj.
			const auto& viewData = match->viewData;
			a_out.view = viewData.viewMat;
			a_out.viewInverse = a_out.view.Invert();
			a_out.projectionUnjittered = a_out.viewInverse * DirectX::SimpleMath::Matrix(viewData.viewProjMatrixUnjittered);
			a_out.posAdjust = DirectX::SimpleMath::Vector3(match->posAdjust.x, match->posAdjust.y, match->posAdjust.z);
			return true;
		}

		/// The camera fields from a PerFrame copy (column-vector matrices in the constant buffer, hence the transposes).
		void FromFrameBuffer(WorldCamera& a_out, const globals::FrameBufferCache& a_frameBuffer)
		{
			const auto& posAdjust = a_frameBuffer.GetCameraPosAdjust();
			a_out.view = a_frameBuffer.GetCameraView().Transpose();
			a_out.viewInverse = a_frameBuffer.GetCameraViewInverse().Transpose();
			a_out.projectionUnjittered = a_frameBuffer.GetCameraProjUnjittered().Transpose();
			a_out.posAdjust = DirectX::SimpleMath::Vector3(posAdjust.x, posAdjust.y, posAdjust.z);
		}

		bool SingleSourceOn()
		{
			return globals::features::upscaling.settings.worldCameraSingleSource;
		}
	}

	WorldCamera GetWorldCamera()
	{
		WorldCamera camera;
		if (!SingleSourceOn() || !globals::state) {
			// Off: PerFrame as it is, what every consumer read before 54o.
			camera.frameBuffer = &globals::game::frameBufferCached;
			camera.source = Source::kFrameBufferCached;
			FromFrameBuffer(camera, globals::game::frameBufferCached);
			return camera;
		}
		const std::uint32_t frame = globals::state->frameCount;
		Source perFrameSource = Source::kFrameBufferCached;
		if (g_snapshotFrame == frame) {
			camera.frameBuffer = &g_snapshot;  // after this frame's world batches
			perFrameSource = Source::kWorldSnapshot;
		} else if (g_worldPassFrame == frame || g_snapshotFrame == UINT32_MAX || frame - g_snapshotFrame > 1u) {
			camera.frameBuffer = &globals::game::frameBufferCached;  // inside this frame's world pass (PerFrame holds the world camera); or no recent world
		} else {
			camera.frameBuffer = &g_snapshot;  // between Present and the next world pass: last frame's world camera
			perFrameSource = Source::kWorldSnapshot;
		}
		if (ReadCameraTable(camera)) {
			camera.source = Source::kCameraTable;
		} else {
			FromFrameBuffer(camera, *camera.frameBuffer);
			camera.source = perFrameSource;
		}
		camera.frameBufferSource = perFrameSource;
		return camera;
	}

	LegacyReadCheck CheckLegacyRead(const WorldCamera& a_world)
	{
		LegacyReadCheck r;
		if (a_world.source == Source::kFrameBufferCached)
			return r;
		WorldCamera legacy;
		FromFrameBuffer(legacy, globals::game::frameBufferCached);  // the #3060 diagnostic: the read it replaces
		r.compared = true;
		r.posDelta = (legacy.posAdjust - a_world.posAdjust).Length();
		DirectX::SimpleMath::Vector3 fwdOld(legacy.viewInverse._31, legacy.viewInverse._32, legacy.viewInverse._33);
		DirectX::SimpleMath::Vector3 fwdWorld(a_world.viewInverse._31, a_world.viewInverse._32, a_world.viewInverse._33);
		fwdOld.Normalize();
		fwdWorld.Normalize();
		r.angleDeg = std::acos(std::clamp(fwdOld.Dot(fwdWorld), -1.0f, 1.0f)) * 57.29578f;
		const float* po = &legacy.projectionUnjittered._11;
		const float* pw = &a_world.projectionUnjittered._11;
		for (int i = 0; i < 16; ++i)
			r.projectionDiffers |= std::abs(po[i] - pw[i]) > 1e-3f * std::max(1.0f, std::abs(pw[i]));
		return r;
	}

	void NoteWorldPassStart()
	{
		if (globals::state)
			g_worldPassFrame = globals::state->frameCount;
	}

	void NoteWorldBatchesDrawn()
	{
		if (!globals::state || !globals::state->inWorld)
			return;
		g_snapshot = globals::game::frameBufferCached;
		g_snapshotFrame = globals::state->frameCount;
	}
}
