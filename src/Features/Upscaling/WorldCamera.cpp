#include "WorldCamera.h"

#include "Features/Upscaling.h"
#include "State.h"
#include "Utils/Game.h"

// (54o) See WorldCamera.h. The camera-table read, the matched PerFrame copies and the last-frame history live here and nowhere else.
namespace UpscalingCamera
{
	namespace
	{
		globals::FrameBufferCache g_upload{};          // the last PerFrame upload that was the world camera
		std::uint32_t g_uploadFrame = UINT32_MAX;      // State::frameCount of that upload
		globals::FrameBufferCache g_previousUpload{};  // the last matched upload of the frame before
		std::uint32_t g_previousFrame = UINT32_MAX;     // State::frameCount of that one
		UploadStats g_stats{};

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

		/// The world root camera's entry: the jittered one the scene draws with, else the unjittered one. Null on VR or when absent.
		const CameraStateEntry* FindTableEntry()
		{
			if (REL::Module::IsVR())
				return nullptr;
			const auto* camera = RE::Main::WorldRootCamera();
			if (!camera || !globals::game::graphicsState)
				return nullptr;
			const auto& table = globals::game::graphicsState->GetRuntimeData().cameraDataCacheA;
			const auto* entries = reinterpret_cast<const CameraStateEntry*>(table.data());
			if (!entries)
				return nullptr;
			const CameraStateEntry* match = nullptr;
			for (std::uint32_t i = 0; i < table.size(); ++i) {
				const auto& entry = entries[i];
				if (entry.referenceCamera != camera)
					continue;
				match = &entry;
				if (entry.useJitter)
					break;
			}
			return match;
		}

		/// A PerFrame copy is the table entry's camera: the same view rotation (PerFrame stores it transposed), the same unjittered projection
		/// (a first-person or shadow upload at the same pose has another projection) and the same PosAdjust. SE/AE only: the table is not read
		/// in VR (FindTableEntry), so in VR no upload is ever verified and the eye index never has to be told apart.
		bool IsCamera(const globals::FrameBufferCache& a_frameBuffer, const CameraStateEntry& a_entry)
		{
			const DirectX::SimpleMath::Matrix proj = a_frameBuffer.GetCameraProjUnjittered().Transpose();
			const auto& tp = a_entry.viewData.projMatrixUnjittered;
			for (int r = 0; r < 4; ++r)
				for (int c = 0; c < 4; ++c)
					if (std::abs(proj.m[r][c] - tp.m[r][c]) > 1e-4f * std::max(1.0f, std::abs(tp.m[r][c])))
						return false;
			const DirectX::SimpleMath::Matrix view = a_frameBuffer.GetCameraView().Transpose();
			const auto& t = a_entry.viewData.viewMat;
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 3; ++c)
					if (std::abs(view.m[r][c] - t.m[r][c]) > 1e-4f)
						return false;
			const auto& p = a_frameBuffer.GetCameraPosAdjust();
			return std::abs(p.x - a_entry.posAdjust.x) < 0.01f && std::abs(p.y - a_entry.posAdjust.y) < 0.01f && std::abs(p.z - a_entry.posAdjust.z) < 0.01f;
		}

		void FromFrameBuffer(WorldCamera& a_out, const globals::FrameBufferCache& a_frameBuffer, std::uint32_t a_eye)
		{
			const auto& posAdjust = a_frameBuffer.GetCameraPosAdjust(a_eye);
			a_out.view = a_frameBuffer.GetCameraView(a_eye).Transpose();
			a_out.viewInverse = a_frameBuffer.GetCameraViewInverse(a_eye).Transpose();
			a_out.projectionUnjittered = a_frameBuffer.GetCameraProjUnjittered(a_eye).Transpose();
			a_out.posAdjust = DirectX::SimpleMath::Vector3(posAdjust.x, posAdjust.y, posAdjust.z);
		}

		/// The engine's view data rebuilt from a PerFrame copy (the table-less fallback while the switch is on).
		RE::BSGraphics::ViewData ViewDataFromFrameBuffer(const globals::FrameBufferCache& a_frameBuffer, std::uint32_t a_eye)
		{
			RE::BSGraphics::ViewData v{};
			v.viewMat = a_frameBuffer.GetCameraView(a_eye).Transpose();
			v.projMat = a_frameBuffer.GetCameraProj(a_eye).Transpose();
			v.viewProjMat = a_frameBuffer.GetCameraViewProj(a_eye).Transpose();
			v.viewProjMatrixUnjittered = a_frameBuffer.GetCameraViewProjUnjittered(a_eye).Transpose();
			v.previousViewProjMatrixUnjittered = a_frameBuffer.GetCameraPreviousViewProjUnjittered(a_eye).Transpose();
			v.projMatrixUnjittered = a_frameBuffer.GetCameraProjUnjittered(a_eye).Transpose();
			const DirectX::SimpleMath::Matrix inv = a_frameBuffer.GetCameraViewInverse(a_eye).Transpose();
			v.viewRight = DirectX::SimpleMath::Vector4(inv._11, inv._12, inv._13, 0.0f);
			v.viewUp = DirectX::SimpleMath::Vector4(inv._21, inv._22, inv._23, 0.0f);
			v.viewForward = DirectX::SimpleMath::Vector4(inv._31, inv._32, inv._33, 0.0f);
			return v;
		}

		RE::NiPoint3 ToNi(const DirectX::SimpleMath::Vector3& a_v)
		{
			return RE::NiPoint3(a_v.x, a_v.y, a_v.z);
		}
	}

	WorldCamera GetWorldCamera(std::uint32_t a_eyeIndex)
	{
		WorldCamera camera;
		camera.rootCamera = RE::Main::WorldRootCamera();
		const bool on = globals::features::upscaling.settings.worldCameraSingleSource && globals::state;
		if (!on) {
			// Off: what every consumer read before 54o.
			camera.frameBuffer = &globals::game::frameBufferCached;
			FromFrameBuffer(camera, globals::game::frameBufferCached, a_eyeIndex);
			if (globals::game::shadowState) {
				camera.viewData = Util::GetCameraData(static_cast<int>(a_eyeIndex));
				camera.eyePosition = Util::GetEyePosition(static_cast<int>(a_eyeIndex));
				camera.averageEyePosition = Util::GetAverageEyePosition();
			}
			if (camera.rootCamera)
				camera.rootPosition = camera.rootCamera->world.translate;
			camera.verticalFovRad = Util::GetVerticalFOVRad();
			return camera;
		}

		camera.singleSource = true;
		const std::uint32_t frame = globals::state->frameCount;
		const CameraStateEntry* entry = FindTableEntry();
		// The PerFrame copy, this frame only: PerFrame as it is while it is the world camera, else this frame's last upload that was. No
		// upload matched yet this frame (early in the frame, the main menu, VR, no table entry): PerFrame as it is, unverified and counted.
		// A match from an earlier frame is never handed out.
		if (entry && IsCamera(globals::game::frameBufferCached, *entry)) {
			camera.frameBuffer = &globals::game::frameBufferCached;
			camera.frameBufferVerified = true;
		} else if (g_uploadFrame == frame) {
			camera.frameBuffer = &g_upload;
			camera.frameBufferSource = Source::kWorldSnapshot;
			camera.frameBufferVerified = true;
		} else {
			camera.frameBuffer = &globals::game::frameBufferCached;
			++g_stats.unverifiedReads;
		}
		if (entry) {
			// The table entry is the current state of the world camera: the same frame as the PerFrame copy chosen above (both "now").
			// Row-vector matrices: viewProj = view * proj, so proj = view^-1 * viewProj.
			camera.view = entry->viewData.viewMat;
			camera.viewInverse = camera.view.Invert();
			camera.projectionUnjittered = camera.viewInverse * DirectX::SimpleMath::Matrix(entry->viewData.viewProjMatrixUnjittered);
			camera.posAdjust = DirectX::SimpleMath::Vector3(entry->posAdjust.x, entry->posAdjust.y, entry->posAdjust.z);
			camera.viewData = entry->viewData;
			camera.source = Source::kCameraTable;
		} else {
			FromFrameBuffer(camera, *camera.frameBuffer, a_eyeIndex);
			camera.viewData = ViewDataFromFrameBuffer(*camera.frameBuffer, a_eyeIndex);
			camera.source = camera.frameBufferSource;
		}
		camera.eyePosition = ToNi(camera.posAdjust);
		camera.rootPosition = camera.eyePosition;
		if (entry || !REL::Module::IsVR()) {
			camera.averageEyePosition = camera.eyePosition;
		} else {
			// VR without a table: the average of the two eyes of the PerFrame copy, as Util::GetAverageEyePosition averages them.
			const auto& e0 = camera.frameBuffer->GetCameraPosAdjust(0);
			const auto& e1 = camera.frameBuffer->GetCameraPosAdjust(1);
			camera.averageEyePosition = RE::NiPoint3((e0.x + e1.x) * 0.5f, (e0.y + e1.y) * 0.5f, (e0.z + e1.z) * 0.5f);
		}
		camera.verticalFovRad = 2.0f * std::atan(1.0f / std::max(std::abs(camera.projectionUnjittered._22), 1e-6f));
		// Last frame's view: the matched upload of exactly the frame before this one.
		if (g_previousFrame != UINT32_MAX && frame - g_previousFrame == 1u) {
			camera.previousViewInverse = g_previousUpload.GetCameraViewInverse(a_eyeIndex).Transpose();
			camera.previousValid = true;
		} else if (g_uploadFrame != UINT32_MAX && g_uploadFrame != frame && frame - g_uploadFrame == 1u) {
			camera.previousViewInverse = g_upload.GetCameraViewInverse(a_eyeIndex).Transpose();  // no upload matched yet this frame
			camera.previousValid = true;
		}
		return camera;
	}

	void NotePerFrameUpload()
	{
		if (!globals::state || !globals::features::upscaling.settings.worldCameraSingleSource)
			return;
		const CameraStateEntry* entry = FindTableEntry();
		if (!entry || !IsCamera(globals::game::frameBufferCached, *entry))
			return;
		const std::uint32_t frame = globals::state->frameCount;
		if (g_uploadFrame != UINT32_MAX && g_uploadFrame != frame) {
			// A new frame's first world upload: the last one of the frame before becomes the history.
			g_previousUpload = g_upload;
			g_previousFrame = g_uploadFrame;
		}
		g_upload = globals::game::frameBufferCached;
		g_uploadFrame = frame;
		++g_stats.matched;
	}

	LegacyReadCheck CheckLegacyRead(const WorldCamera& a_world)
	{
		LegacyReadCheck r;
		if (!a_world.singleSource)
			return r;
		WorldCamera legacy;
		FromFrameBuffer(legacy, globals::game::frameBufferCached, 0);  // the #3060 diagnostic: the read it replaces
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

	UploadStats GetUploadStats()
	{
		return g_stats;
	}
}
