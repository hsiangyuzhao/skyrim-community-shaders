#include "WorldCamera.h"

#include "Features/Upscaling.h"
#include "State.h"
#include "Utils/Game.h"
#include "Utils/Batch39Engine.h"  // (54r F5) InDepthPrepass (54s: the record of the prepass uploads)

#include <atomic>
#include <bit>
#include <mutex>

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
		globals::FrameBufferCache g_tableBuilt{};  // (54o rework 5) BuildFromTable output (keyed on g_tableBuiltKey)
		std::uint32_t g_countFrame = UINT32_MAX;
		std::uint32_t g_matchesThisFrame = 0;
		bool g_tablePresentLastFrame = false;
		bool g_loggedFirstMatch = false;
		bool g_loggedNoMatch = false;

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
		CameraStateEntry g_tableBuiltKey{};          // (54o rework 6) the entry snapshot g_tableBuilt was built from (cache key: its bytes)
		bool g_tableBuiltValid = false;
		CameraStateEntry g_tableSnap{};              // (54o rework 6) the last entry snapshot of g_tableSnapFrame
		std::uint32_t g_tableSnapFrame = UINT32_MAX;
		CameraStateEntry g_previousTableSnap{};      // the last entry snapshot of the frame before
		std::uint32_t g_previousTableSnapFrame = UINT32_MAX;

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

		/// The entry's unjittered projection, the one derivation every use shares: row-vector viewProj = view * proj, so proj = view^-1 * viewProj.
		DirectX::SimpleMath::Matrix TableProjectionUnjittered(const CameraStateEntry& a_entry)
		{
			const DirectX::SimpleMath::Matrix view = a_entry.viewData.viewMat;
			return view.Invert() * DirectX::SimpleMath::Matrix(a_entry.viewData.viewProjMatrixUnjittered);
		}

		/// A PerFrame copy is the table entry's camera: the same view rotation (PerFrame stores it transposed), the same unjittered projection
		/// (TableProjectionUnjittered; a first-person or shadow upload at the same pose has another projection) and the same PosAdjust. SE/AE
		/// only: the table is not read in VR (FindTableEntry), so in VR no upload is ever verified and the eye index never has to be told apart.
		bool IsCamera(const globals::FrameBufferCache& a_frameBuffer, const CameraStateEntry& a_entry)
		{
			const DirectX::SimpleMath::Matrix proj = a_frameBuffer.GetCameraProjUnjittered().Transpose();
			const DirectX::SimpleMath::Matrix tp = TableProjectionUnjittered(a_entry);
			for (int r = 0; r < 4; ++r)
				for (int c = 0; c < 4; ++c)
					if (std::abs(proj.m[r][c] - tp.m[r][c]) > 1e-3f * std::max(1.0f, std::abs(tp.m[r][c])))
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

		/// (54o rework 5) The PerFrame-equivalent of the table entry, for a frame in which no upload matched yet. Camera fields, all from the entry
		/// (row-vector matrices, stored transposed as PerFrame does): CameraView = viewMat; CameraViewInverse = viewMat^-1; CameraViewProj =
		/// viewProjMat; CameraViewProjUnjittered = viewProjMatrixUnjittered; CameraPreviousViewProjUnjittered = previousViewProjMatrixUnjittered;
		/// CameraProjUnjittered = view^-1 * viewProjUnjittered (TableProjectionUnjittered); CameraProj = view^-1 * viewProj; the three remaining
		/// inverses computed from those; CameraPosAdjust.xyz = posAdjust, CameraPreviousPosAdjust.xyz = previousPosAdjust. Fields the table does
		/// not hold (not camera data): FrameParams (inverse gamma, flags), DynamicResolutionParams1/2, CameraPosAdjust.w and
		/// CameraPreviousPosAdjust.w (fDRClampOffset): copied from the latest PerFrame upload, which carries this session's values for them.
		void BuildFromTable(globals::FrameBufferCache& a_out, const CameraStateEntry& a_entry)
		{
			using DirectX::SimpleMath::Matrix;
			const auto& vd = a_entry.viewData;
			const Matrix view = vd.viewMat;
			const Matrix viewInverse = view.Invert();
			const Matrix viewProj = vd.viewProjMat;
			const Matrix viewProjUnjittered = vd.viewProjMatrixUnjittered;
			const Matrix projUnjittered = TableProjectionUnjittered(a_entry);
			const Matrix proj = viewInverse * viewProj;
			auto& fb = a_out.nonVR;
			fb = globals::game::frameBufferCached.nonVR;  // the non-camera fields listed above
			fb.CameraView = view.Transpose();
			fb.CameraProj = proj.Transpose();
			fb.CameraViewProj = viewProj.Transpose();
			fb.CameraViewProjUnjittered = viewProjUnjittered.Transpose();
			fb.CameraPreviousViewProjUnjittered = Matrix(vd.previousViewProjMatrixUnjittered).Transpose();
			fb.CameraProjUnjittered = projUnjittered.Transpose();
			fb.CameraProjUnjitteredInverse = projUnjittered.Invert().Transpose();
			fb.CameraViewInverse = viewInverse.Transpose();
			fb.CameraViewProjInverse = viewProj.Invert().Transpose();
			fb.CameraProjInverse = proj.Invert().Transpose();
			fb.CameraPosAdjust = float4(a_entry.posAdjust.x, a_entry.posAdjust.y, a_entry.posAdjust.z, fb.CameraPosAdjust.w);
			fb.CameraPreviousPosAdjust = float4(a_entry.previousPosAdjust.x, a_entry.previousPosAdjust.y, a_entry.previousPosAdjust.z, fb.CameraPreviousPosAdjust.w);
		}

		/// (54o rework 5) Per-frame match counting: closes the previous frame's count when the frame changes, and logs the first frame with a
		/// match and a long run of frames without one (the in-game check that the switch works).
		void RollFrame(std::uint32_t a_frame, bool a_tablePresent)
		{
			if (g_countFrame == a_frame)
				return;
			if (g_countFrame != UINT32_MAX) {
				g_stats.matchedLastFrame = g_matchesThisFrame;
				if (g_matchesThisFrame > 0) {
					g_stats.framesWithoutMatch = 0;
					if (!g_loggedFirstMatch) {
						g_loggedFirstMatch = true;
						logger::info("[World Camera] world camera constants identified: {} matched PerFrame upload(s) in frame {}", g_matchesThisFrame, g_countFrame);
					}
				} else if (g_tablePresentLastFrame) {
					++g_stats.framesWithoutMatch;
					if (g_stats.framesWithoutMatch == 600 && !g_loggedNoMatch) {
						g_loggedNoMatch = true;
						logger::warn("[World Camera] no PerFrame upload matched the world camera for 600 frames with its table entry present: "
									 "consumers get the table-built constants (status: Upscaling > Advanced > Camera (A/B))");
					}
				}
			}
			g_countFrame = a_frame;
			g_matchesThisFrame = 0;
			g_tablePresentLastFrame = a_tablePresent;
		}

		/// (54o rework 7) Thread evidence for the unlocked memcpy of the table entry. The engine's write of cameraDataCacheA is not hooked here;
		/// the observable proxy is the PerFrame upload (Globals.cpp ID3D11DeviceContext_Unmap -> CacheFramebuffer -> NotePerFrameUpload), which
		/// the engine fills from the same camera state when it sets a camera up. Logged once: the upload thread, and every distinct thread that
		/// calls GetWorldCamera (up to 8), with a warning if a caller is not the upload thread.
		std::atomic<DWORD> g_uploadThread{ 0 };
		std::mutex g_threadLogMutex;
		DWORD g_callerThreads[8]{};
		std::uint32_t g_callerThreadCount = 0;
		bool g_callerThreadsFull = false;

		void NoteCallerThread()
		{
			thread_local bool noted = false;  // one lock per thread, ever (GetWorldCamera is called many times a frame)
			if (noted)
				return;
			noted = true;
			const DWORD self = GetCurrentThreadId();
			std::lock_guard lock(g_threadLogMutex);
			for (std::uint32_t i = 0; i < g_callerThreadCount; ++i)
				if (g_callerThreads[i] == self)
					return;
			if (g_callerThreadCount == std::size(g_callerThreads)) {
				if (!g_callerThreadsFull) {
					g_callerThreadsFull = true;
					logger::warn("[World Camera] more than {} threads call GetWorldCamera; further ones are not logged", std::size(g_callerThreads));
				}
				return;
			}
			g_callerThreads[g_callerThreadCount++] = self;
			const DWORD upload = g_uploadThread.load();
			if (upload == 0 || upload == self)
				logger::info("[World Camera] GetWorldCamera called on thread {} (PerFrame uploads seen on thread {})", self, upload);
			else
				logger::warn("[World Camera] GetWorldCamera called on thread {}, PerFrame uploads (engine camera setup) on thread {}: the table entry is "
							 "copied without a lock from another thread than its writer", self, upload);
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

		/// (V2 M2/M3) The frame record: the player's world position and the engine's real time step, written by every world-camera read and
		/// every PerFrame upload, so the last record of a frame is taken while that frame renders (after the game update moved the player and
		/// the camera). The last record of the frame before is the history. The one place motion blur's player position and frame time are read.
		struct FrameRecord
		{
			RE::NiPoint3 player{};
			bool playerKnown = false;
			float realSeconds = 0.0f;  ///< BSTimer::realTimeDelta (wall clock between engine frames; not the game-time delta, not 0 while paused)
		};
		std::mutex g_recordMutex;  // GetWorldCamera may be called off the render thread (NoteCallerThread logs it)
		FrameRecord g_record{};
		std::uint32_t g_recordFrame = UINT32_MAX;
		FrameRecord g_previousRecord{};
		std::uint32_t g_previousRecordFrame = UINT32_MAX;

		void NoteFrameRecord(std::uint32_t a_frame)
		{
			FrameRecord r;
			if (const auto* player = RE::PlayerCharacter::GetSingleton()) {
				r.player = player->GetPosition();
				r.playerKnown = true;
			}
			if (const auto* timer = RE::BSTimer::GetSingleton())
				r.realSeconds = timer->realTimeDelta;
			std::lock_guard lock(g_recordMutex);
			if (g_recordFrame != a_frame) {
				if (g_recordFrame != UINT32_MAX) {
					g_previousRecord = g_record;
					g_previousRecordFrame = g_recordFrame;
				}
				g_recordFrame = a_frame;
			}
			g_record = r;
		}

		void FillFrameRecord(WorldCamera& a_out, std::uint32_t a_frame)
		{
			std::lock_guard lock(g_recordMutex);
			if (g_recordFrame != a_frame)
				return;
			a_out.playerPosition = g_record.player;
			a_out.realFrameSeconds = g_record.realSeconds;
			if (g_record.playerKnown && g_previousRecord.playerKnown && g_previousRecordFrame != UINT32_MAX && a_frame - g_previousRecordFrame == 1u) {
				a_out.previousPlayerPosition = g_previousRecord.player;
				a_out.playerValid = true;
			}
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
			if (globals::state) {
				NoteFrameRecord(globals::state->frameCount);
				FillFrameRecord(camera, globals::state->frameCount);
			}
			return camera;
		}

		camera.singleSource = true;
		NoteCallerThread();
		const std::uint32_t frame = globals::state->frameCount;
		// (54o rework 6) One snapshot of the table entry per call: every field of this WorldCamera is derived from it (or, without a table, from
		// one PerFrame copy), so nothing in one result can come from two states of the entry.
		const CameraStateEntry* live = FindTableEntry();
		CameraStateEntry snapshot{};
		if (live)
			std::memcpy(&snapshot, live, sizeof(CameraStateEntry));
		const CameraStateEntry* entry = live ? &snapshot : nullptr;
		RollFrame(frame, entry != nullptr);
		if (entry) {
			// Per-frame table history (last frame's view when no upload ever matched).
			if (g_tableSnapFrame != frame) {
				if (g_tableSnapFrame != UINT32_MAX) {
					g_previousTableSnap = g_tableSnap;
					g_previousTableSnapFrame = g_tableSnapFrame;
				}
				g_tableSnapFrame = frame;
			}
			g_tableSnap = snapshot;
		}
		// The PerFrame copy, always this frame's and this camera's:
		//  - this frame's last upload that matched the world camera, while it still matches the snapshot (the one way a verified upload is
		//    handed out; PerFrame as it is is never taken on its own, so a still camera cannot pick up frame N-1's upload);
		//  - no upload matched yet this frame (start of the frame, shadow maps, early prepasses): the PerFrame-equivalent built from the
		//    snapshot (BuildFromTable), rebuilt whenever the entry's bytes differ from the ones it was built from;
		//  - no table at all (VR, no world root camera): PerFrame as it is, frameBufferVerified = false, counted in the status line.
		// A match from an earlier frame is never handed out.
		if (g_uploadFrame == frame && entry && IsCamera(g_upload, *entry)) {
			camera.frameBuffer = &g_upload;
			camera.frameBufferSource = Source::kWorldSnapshot;
			camera.frameBufferVerified = true;
		} else if (entry) {
			if (!g_tableBuiltValid || std::memcmp(&g_tableBuiltKey, entry, sizeof(CameraStateEntry)) != 0) {
				BuildFromTable(g_tableBuilt, *entry);
				std::memcpy(&g_tableBuiltKey, entry, sizeof(CameraStateEntry));
				g_tableBuiltValid = true;
			}
			camera.frameBuffer = &g_tableBuilt;
			camera.frameBufferSource = Source::kCameraTable;
			camera.frameBufferVerified = true;  // the world camera itself: built from its table entry
			++g_stats.tableBuiltReads;
		} else {
			camera.frameBuffer = &globals::game::frameBufferCached;
			++g_stats.unverifiedReads;
		}
		if (entry) {
			// Row-vector matrices: viewProj = view * proj, so proj = view^-1 * viewProj. All from the same snapshot as the PerFrame copy above
			// (a matched upload equals it within the IsCamera tolerances).
			camera.view = entry->viewData.viewMat;
			camera.viewInverse = camera.view.Invert();
			camera.projectionUnjittered = TableProjectionUnjittered(*entry);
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
		} else if (g_previousTableSnapFrame != UINT32_MAX && frame - g_previousTableSnapFrame == 1u) {
			// (54o rework 6) No upload matched last frame: last frame's table snapshot of the world camera (never the current view as "previous").
			camera.previousViewInverse = DirectX::SimpleMath::Matrix(g_previousTableSnap.viewData.viewMat).Invert();
			camera.previousValid = true;
		}
		NoteFrameRecord(frame);
		FillFrameRecord(camera, frame);
		return camera;
	}

	namespace
	{
		// (54s F5 fix) The depth reconstruction's projection (GetDepthCamera). The rule is DepthCameraSelect::Resolve (DepthCameraSelect.h); here
		// only its inputs are recorded during the prepass (the uploads with their raw bytes, the draws with the viewport bound at them) and its
		// result is turned into the one copy every reconstruction reads.
		namespace DCS = DepthCameraSelect;
		DCS::Record g_prepassRecord{};
		globals::FrameBufferCache g_prepassFrameBuffers[DCS::kMaxUploads]{};  // the bytes of each recorded upload (unfolded)
		float g_prepassUploadViewport[DCS::kMaxUploads][2]{};                  // logs and captures only: the viewport at the moment of the upload
		std::uint32_t g_prepassFrame = UINT32_MAX;                              // State::frameCount of g_prepassRecord
		DCS::WorldReference g_prepassWorld{};                                   // the world camera the last resolution compared with
		DCS::Selection g_selection{};
		std::uint32_t g_selectionFrame = UINT32_MAX;  // State::frameCount of g_selection
		DCS::History g_depthHistory{};                // the last selected frame's depth range (the fallback's)
		globals::FrameBufferCache g_depthUpload{};    // the selected upload, its draws' depth range folded in
		globals::FrameBufferCache g_depthFallback{};  // the world camera, the last selected frame's depth range folded in
		std::uint32_t g_depthLookFrame = UINT32_MAX;  // the last frame GetDepthCamera counted
		DepthCameraStats g_depthStats{};
		std::uint32_t g_depthLogged = 0;
		std::uint32_t g_depthErrorsLogged = 0;
		bool g_loggedFallback[4]{};

		/// (54r F5) A viewport depth range into a copy's projections (HLSL row_major, mul(M, v): the stored depth is MinDepth w + (MaxDepth -
		/// MinDepth) z): forward matrices' z row, inverse matrices' z and w columns. 0 to 1: nothing.
		void FoldDepthRange(globals::FrameBuffer& io_fb, float a_min, float a_max)
		{
			if (a_min == 0.0f && a_max == 1.0f)
				return;
			const float scale = a_max - a_min;
			if (!(std::abs(scale) > 1e-6f))
				return;
			for (DirectX::SimpleMath::Matrix* m : { &io_fb.CameraProj, &io_fb.CameraViewProj, &io_fb.CameraViewProjUnjittered, &io_fb.CameraProjUnjittered })
				for (int c = 0; c < 4; ++c)
					m->m[2][c] = a_min * m->m[3][c] + scale * m->m[2][c];
			for (DirectX::SimpleMath::Matrix* m : { &io_fb.CameraViewProjInverse, &io_fb.CameraProjInverse, &io_fb.CameraProjUnjitteredInverse })
				for (int r = 0; r < 4; ++r) {
					const float col2 = m->m[r][2];
					m->m[r][2] = col2 / scale;
					m->m[r][3] -= col2 * a_min / scale;
				}
		}

		DCS::Upload UploadOf(const globals::FrameBufferCache& a_fb, bool a_atEntry)
		{
			DCS::Upload u;
			const DirectX::SimpleMath::Matrix view = a_fb.nonVR.CameraView.Transpose();  // row-vector, as the camera table's viewMat
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 3; ++c)
					u.view[r][c] = view.m[r][c];
			u.posAdjust[0] = a_fb.nonVR.CameraPosAdjust.x;
			u.posAdjust[1] = a_fb.nonVR.CameraPosAdjust.y;
			u.posAdjust[2] = a_fb.nonVR.CameraPosAdjust.z;
			for (int c = 0; c < 4; ++c)
				u.projRow2[c] = a_fb.nonVR.CameraProj.m[2][c];
			u.atEntry = a_atEntry;
			return u;
		}

		/// This frame's world camera (the camera table's entry for the world root camera): the reference of the main-camera test.
		DCS::WorldReference WorldReferenceNow()
		{
			DCS::WorldReference w;
			const CameraStateEntry* live = FindTableEntry();
			if (!live)
				return w;
			CameraStateEntry snapshot{};
			std::memcpy(&snapshot, live, sizeof(CameraStateEntry));
			const DirectX::SimpleMath::Matrix view = snapshot.viewData.viewMat;
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 3; ++c)
					w.view[r][c] = view.m[r][c];
			w.posAdjust[0] = snapshot.posAdjust.x;
			w.posAdjust[1] = snapshot.posAdjust.y;
			w.posAdjust[2] = snapshot.posAdjust.z;
			w.valid = true;
			return w;
		}

		/// Starts this frame's record when the frame changed (every prepass of a frame adds to the same record).
		void BeginRecordFrame(std::uint32_t a_frame)
		{
			if (g_prepassFrame == a_frame)
				return;
			g_prepassRecord.Clear();
			g_prepassFrame = a_frame;
		}

		void AddRecordedUpload(const globals::FrameBufferCache& a_fb, bool a_atEntry)
		{
			const std::uint32_t slot = g_prepassRecord.uploadCount;
			g_prepassRecord.AddUpload(UploadOf(a_fb, a_atEntry));
			if (g_prepassRecord.uploadCount == slot)
				return;  // past kMaxUploads (counted in the record)
			g_prepassFrameBuffers[slot] = a_fb;
			UINT viewports = 1;
			D3D11_VIEWPORT vp{};
			if (globals::d3d::context)
				globals::d3d::context->RSGetViewports(&viewports, &vp);  // log / capture only: never the depth range (the draws' is)
			g_prepassUploadViewport[slot][0] = viewports ? vp.MinDepth : -1.0f;
			g_prepassUploadViewport[slot][1] = viewports ? vp.MaxDepth : -1.0f;
		}

		/// Rule 4: upload number -> camera (near plane, PosAdjust, main or not) -> viewports of its draws, and the choice.
		void LogPrepass(std::uint32_t a_frame, const char* a_why)
		{
			const auto& r = g_prepassRecord;
			const auto& s = g_selection;
			logger::info("[World Camera] (54s F5) frame {} ({}): {} prepass upload(s){}, {} draw group(s){}; world camera {}", a_frame, a_why, r.uploadCount,
				r.uploadsDropped ? std::format(" (+{} not recorded)", r.uploadsDropped) : std::string{}, r.groupCount,
				r.drawsDropped ? std::format(" (+{} draws not recorded)", r.drawsDropped) : std::string{},
				g_prepassWorld.valid ? std::format("posAdjust ({:.3f} {:.3f} {:.3f})", g_prepassWorld.posAdjust[0], g_prepassWorld.posAdjust[1], g_prepassWorld.posAdjust[2]) :
									   std::string("not available"));
			for (std::uint32_t i = 0; i < r.uploadCount; ++i) {
				const auto& u = r.uploads[i];
				float viewDelta = 0.0f, posDelta = 0.0f;
				for (int a = 0; a < 3; ++a) {
					for (int b = 0; b < 3; ++b)
						viewDelta = std::max(viewDelta, std::abs(u.view[a][b] - g_prepassWorld.view[a][b]));
					posDelta = std::max(posDelta, std::abs(u.posAdjust[a] - g_prepassWorld.posAdjust[a]));
				}
				std::string draws;
				for (std::uint32_t g = 0; g < r.groupCount; ++g)
					if (r.groups[g].upload == static_cast<std::int32_t>(i))
						draws += std::format(" [viewport {:.9g}..{:.9g}: {} world, {} character]", r.groups[g].minDepth, r.groups[g].maxDepth, r.groups[g].world, r.groups[g].character);
				logger::info("[World Camera] (54s F5)   upload #{}{} -> camera near {:.6g} (row 2 {:.9g} {:.9g}) posAdjust ({:.3f} {:.3f} {:.3f}) {} (view max diff {:.3g}, posAdjust max diff {:.3g}) "
							 "-> viewport at upload {:.9g}..{:.9g}, draws:{}{}",
					i, u.atEntry ? " (bound at prepass entry)" : "", DCS::NearPlane(u.projRow2), u.projRow2[2], u.projRow2[3], u.posAdjust[0], u.posAdjust[1], u.posAdjust[2],
					(s.mainMask >> i) & 1u ? "MAIN" : "other camera", viewDelta, posDelta, g_prepassUploadViewport[i][0], g_prepassUploadViewport[i][1], draws.empty() ? " none" : draws,
					s.outcome == DCS::Outcome::kSelected && s.upload == static_cast<std::int32_t>(i) ? "  <== SELECTED" : "");
			}
			for (std::uint32_t g = 0; g < r.groupCount; ++g)
				if (r.groups[g].upload < 0)
					logger::info("[World Camera] (54s F5)   draws with no recorded upload: [viewport {:.9g}..{:.9g}: {} world, {} character]", r.groups[g].minDepth, r.groups[g].maxDepth,
						r.groups[g].world, r.groups[g].character);
			logger::info("[World Camera] (54s F5)   result: {}; depth range {:.9g}..{:.9g} ({} of {} main-camera draws at it; {} draws with another camera excluded); mixed viewports {}; "
						 "world / character viewport {:.9g}..{:.9g} / {:.9g}..{:.9g}{}",
				DCS::OutcomeName(s.outcome), s.minDepth, s.maxDepth, s.chosenDraws, s.mainDraws, s.otherDraws, s.mixedViewports ? "yes" : "no", s.worldMin, s.worldMax,
				s.characterMin, s.characterMax, s.worldCharacterConflict ? " CONFLICT (error, counted)" : "");
		}
	}

	DepthCamera GetDepthCamera()
	{
		DepthCamera camera;
		const std::uint32_t frame = globals::state ? globals::state->frameCount : 0u;
		const bool resolved = !REL::Module::IsVR() && g_selectionFrame == frame;
		// Not resolved this frame (a read before the prepass ended, a frame without one, VR): the rule's no-prepass fallback.
		const DCS::Selection s = resolved ? g_selection : DCS::Resolve(nullptr, DCS::WorldReference{}, g_depthHistory);
		camera.minDepth = s.minDepth;
		camera.maxDepth = s.maxDepth;
		if (s.outcome == DCS::Outcome::kSelected) {
			camera.frameBuffer = &g_depthUpload;
			camera.fromPrepass = true;
		} else {
			// Rule 3: the world camera with the last selected frame's depth range.
			const globals::FrameBufferCache* world = GetWorldCamera().frameBuffer;
			if (s.minDepth == 0.0f && s.maxDepth == 1.0f) {
				camera.frameBuffer = world;
			} else {
				g_depthFallback = *world;
				FoldDepthRange(g_depthFallback.nonVR, s.minDepth, s.maxDepth);
				camera.frameBuffer = &g_depthFallback;
			}
		}
		camera.outcome = s.outcome;
		if (g_depthLookFrame != frame) {
			g_depthLookFrame = frame;
			if (!resolved && !REL::Module::IsVR()) {
				++g_depthStats.noPrepassFrames;
				if (!g_loggedFallback[static_cast<int>(DCS::Outcome::kNoPrepass)]) {
					g_loggedFallback[static_cast<int>(DCS::Outcome::kNoPrepass)] = true;
					logger::warn("[World Camera] (54s F5) frame {}: the depth camera was read before any prepass was recorded this frame: the world camera with the last selected "
								 "frame's depth range {:.9g}..{:.9g} (counted: Upscaling > Advanced > Camera (A/B))",
						frame, s.minDepth, s.maxDepth);
				}
			}
		}
		return camera;
	}

	DepthCameraStats GetDepthCameraStats() { return g_depthStats; }

	PrepassReport GetPrepassReport()
	{
		PrepassReport report;
		report.frame = g_prepassFrame;
		report.resolvedFrame = g_selectionFrame;
		report.record = g_prepassRecord;
		report.selection = g_selection;
		report.world = g_prepassWorld;
		report.frameBuffers = g_prepassFrameBuffers;
		report.uploadViewports = g_prepassUploadViewport;
		return report;
	}

	void NotePrepassBegin()
	{
		if (!globals::state || REL::Module::IsVR())
			return;
		BeginRecordFrame(globals::state->frameCount);
		// The PerFrame already bound: the draws before this prepass's own first upload are made with it.
		AddRecordedUpload(globals::game::frameBufferCached, true);
	}

	void NotePrepassDraw(bool a_character)
	{
		if (!globals::state || REL::Module::IsVR() || g_prepassFrame != globals::state->frameCount || !globals::d3d::context)
			return;
		UINT viewports = 1;
		D3D11_VIEWPORT vp{};
		globals::d3d::context->RSGetViewports(&viewports, &vp);  // after the draw: the viewport it was made with
		if (viewports == 0)
			return;  // no viewport bound: the draw wrote nothing
		g_prepassRecord.AddDraw(vp.MinDepth, vp.MaxDepth, a_character);
	}

	void NotePrepassEnd()
	{
		if (!globals::state || REL::Module::IsVR() || g_prepassFrame != globals::state->frameCount)
			return;
		const std::uint32_t frame = globals::state->frameCount;
		const bool first = g_selectionFrame != frame;
		g_prepassWorld = WorldReferenceNow();
		g_selection = DCS::Resolve(&g_prepassRecord, g_prepassWorld, g_depthHistory);
		g_selectionFrame = frame;
		const auto& s = g_selection;
		if (s.outcome == DCS::Outcome::kSelected) {
			g_depthUpload = g_prepassFrameBuffers[s.upload];
			FoldDepthRange(g_depthUpload.nonVR, s.minDepth, s.maxDepth);
		}
		if (first) {
			// Counted once per frame (a second prepass of the same frame re-resolves with everything recorded so far).
			switch (s.outcome) {
			case DCS::Outcome::kSelected:
				++g_depthStats.selectedFrames;
				break;
			case DCS::Outcome::kNoMainUpload:
				++g_depthStats.noMainUploadFrames;
				break;
			case DCS::Outcome::kNoDraws:
				++g_depthStats.noDrawsFrames;
				break;
			default:
				++g_depthStats.noPrepassFrames;
				break;
			}
			g_depthStats.mixedViewportFrames += s.mixedViewports ? 1u : 0u;
			g_depthStats.worldCharacterConflictFrames += s.worldCharacterConflict ? 1u : 0u;
		}
		g_depthStats.lastOutcome = s.outcome;
		g_depthStats.minDepth = s.minDepth;
		g_depthStats.maxDepth = s.maxDepth;
		g_depthStats.lastUploads = g_prepassRecord.uploadCount;
		g_depthStats.lastMainUploads = static_cast<std::uint32_t>(std::popcount(s.mainMask));
		if (g_depthLogged < 3 || frame % 3600u == 0u) {
			++g_depthLogged;
			LogPrepass(frame, "periodic");
		} else if (s.worldCharacterConflict && g_depthErrorsLogged < 3) {
			++g_depthErrorsLogged;
			logger::error("[World Camera] (54s F5) frame {}: the world draws' and the character draws' viewports differ in the depth prepass (counted)", frame);
			LogPrepass(frame, "world / character viewport conflict");
		} else if (s.outcome != DCS::Outcome::kSelected && !g_loggedFallback[static_cast<int>(s.outcome)]) {
			g_loggedFallback[static_cast<int>(s.outcome)] = true;
			logger::warn("[World Camera] (54s F5) frame {}: {} (counted)", frame, DCS::OutcomeName(s.outcome));
			LogPrepass(frame, "first fallback of its kind");
		}
	}

	void NotePerFrameUpload()
	{
		// (54s F5 fix) Inside the depth prepass: every upload is recorded (never copied over the reconstruction's projection; NotePrepassEnd
		// chooses by DepthCameraSelect::Resolve).
		if (globals::state && !REL::Module::IsVR() && Batch39Engine::InDepthPrepass()) {
			BeginRecordFrame(globals::state->frameCount);
			AddRecordedUpload(globals::game::frameBufferCached, false);
		}
		if (!globals::state || !globals::features::upscaling.settings.worldCameraSingleSource)
			return;
		if (DWORD expected = 0; g_uploadThread.compare_exchange_strong(expected, GetCurrentThreadId())) {
			logger::info("[World Camera] PerFrame uploads (engine camera setup) on thread {}", GetCurrentThreadId());
			std::lock_guard lock(g_threadLogMutex);  // callers logged before the first upload: compare them now
			for (std::uint32_t i = 0; i < g_callerThreadCount; ++i)
				if (g_callerThreads[i] != GetCurrentThreadId())
					logger::warn("[World Camera] GetWorldCamera caller thread {} differs from the PerFrame upload thread {}", g_callerThreads[i], GetCurrentThreadId());
		}
		const CameraStateEntry* entry = FindTableEntry();
		if (!entry || !IsCamera(globals::game::frameBufferCached, *entry))
			return;
		const std::uint32_t frame = globals::state->frameCount;
		NoteFrameRecord(frame);  // (V2) with the world camera's own upload
		RollFrame(frame, true);
		++g_matchesThisFrame;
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
