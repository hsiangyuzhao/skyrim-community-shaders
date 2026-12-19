#pragma once

#include "Globals.h"

// (54o, official #3060 / open-shaders#1143) The world camera for DLSS SR / RR / DLSS-G.
// frameBufferCached holds whichever camera uploaded PerFrame last, which can be the first-person, a screen-space or a menu camera by the
// time Streamline's constants are submitted. The engine's camera table keys entries on (camera, useJitter) and keeps the world root
// camera's entry for the frame; the PerFrame snapshot taken right after the world batches draw (Deferred.cpp) is the fallback.
namespace UpscalingCamera
{
	/** @brief The world camera's unjittered transforms for a frame, in row-vector (DirectXMath) convention. */
	struct WorldCamera
	{
		DirectX::SimpleMath::Matrix view;
		DirectX::SimpleMath::Matrix viewInverse;
		DirectX::SimpleMath::Matrix projectionUnjittered;
		DirectX::SimpleMath::Vector3 posAdjust;
	};

	/** @brief Where GetWorldCamera's answer came from. */
	enum class Source : std::uint8_t
	{
		kCameraTable,       ///< the engine camera table's world root camera entry
		kWorldSnapshot,     ///< PerFrame as it was right after the world batches drew this frame
		kFrameBufferCached  ///< neither: whatever uploaded PerFrame last (the old read)
	};

	namespace detail
	{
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

		/**
		 * @brief Reads the world camera from the engine camera table: the jittered entry the scene draws with, else the unjittered one.
		 * @return False when the table has no entry for the world camera (or on VR).
		 */
		inline bool ReadCameraTable(WorldCamera& a_out)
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
			// The table stores row-vector matrices: viewProj = view * proj, so proj = view^-1 * viewProj.
			const auto& viewData = match->viewData;
			a_out.view = viewData.viewMat;
			a_out.viewInverse = a_out.view.Invert();
			a_out.projectionUnjittered = a_out.viewInverse * DirectX::SimpleMath::Matrix(viewData.viewProjMatrixUnjittered);
			a_out.posAdjust = DirectX::SimpleMath::Vector3(match->posAdjust.x, match->posAdjust.y, match->posAdjust.z);
			return true;
		}

		/** @brief The camera in a PerFrame copy (column-vector matrices in the constant buffer, hence the transposes). */
		inline WorldCamera FromFrameBuffer(const globals::FrameBufferCache& a_frameBuffer)
		{
			WorldCamera camera;
			const auto& posAdjust = a_frameBuffer.GetCameraPosAdjust();
			camera.view = a_frameBuffer.GetCameraView().Transpose();
			camera.viewInverse = a_frameBuffer.GetCameraViewInverse().Transpose();
			camera.projectionUnjittered = a_frameBuffer.GetCameraProjUnjittered().Transpose();
			camera.posAdjust = DirectX::SimpleMath::Vector3(posAdjust.x, posAdjust.y, posAdjust.z);
			return camera;
		}
	}

	/** @brief The world camera: camera table, else this frame's post-world PerFrame snapshot, else frameBufferCached. */
	inline WorldCamera GetWorldCamera(Source* a_source = nullptr)
	{
		WorldCamera camera;
		Source source = Source::kCameraTable;
		if (!detail::ReadCameraTable(camera)) {
			source = globals::game::HasWorldFrameBuffer() ? Source::kWorldSnapshot : Source::kFrameBufferCached;
			camera = detail::FromFrameBuffer(globals::game::GetWorldFrameBuffer());
		}
		if (a_source)
			*a_source = source;
		return camera;
	}

	/** @brief The old read: frameBufferCached as it is at the moment of the call. */
	inline WorldCamera GetFrameBufferCamera()
	{
		return detail::FromFrameBuffer(globals::game::frameBufferCached);
	}
}
