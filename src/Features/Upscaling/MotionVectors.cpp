#include "MotionVectors.h"

#include "Deferred.h"
#include "Features/RayTracing/Wind.h"
#include "Features/Upscaling.h"
#include "ShaderCache.h"
#include "State.h"
#include "Util.h"

#include <intrin.h>

namespace MotionVectors
{
	namespace
	{
		// ---- The vertex-stage switch (Lighting.hlsl TREE_ANIM, VS b3) ------------------------------------------------
		struct VertexSwitchesCB
		{
			uint32_t treeSwayUsePrevious = 0;  // 1 = new (WindTimers.y), 0 = old (also when nothing is bound)
			uint32_t pad[3]{};
		};
		static_assert(sizeof(VertexSwitchesCB) == 16);
		constexpr UINT kVertexSlot = 3;  // free in every Lighting vertex shader (engine: b0-b2, b9, b10, b12, VR b13)

		std::unique_ptr<ConstantBuffer> vertexCB;
		bool vertexCBFailed = false;
		uint32_t vertexCBValue = UINT32_MAX;  // what the buffer holds (UINT32_MAX = never written)
		uint32_t vertexBindFrame = UINT32_MAX;

		// VS b3 occupancy, read back at the first TreeAnim G-buffer draw of a frame.
		uint32_t b3CheckedFrame = UINT32_MAX;
		uint64_t b3MismatchFrames = 0;

		// ---- The WindTimers.y check -------------------------------------------------------------------------------------
		// Engine (SE 1.5.97 BSLightingShader::SetupGeometry 0x1412F510A-0x1412F5142): WindTimers.x = 6 x node +0x164,
		// WindTimers.y = 6 x node +0x168, then +0x164 is copied into +0x168. So .y is last frame's .x only for the first Lighting
		// draw of the node in a frame; later draws of the same node (other shapes of the plant, earlier passes) get .y == .x.
		struct WindNode
		{
			float x = 0.0f, prevX = 0.0f;
			uint32_t frame = UINT32_MAX, prevFrame = UINT32_MAX;
		};
		ankerl::unordered_dense::map<const void*, WindNode> windNodes;
		constexpr uint32_t kWindSamplesPerFrame = 64;   // sampled TreeAnim draws per frame (bounded cost)
		constexpr uint64_t kWindConfirmMatches = 100;   // matches needed before the new path may run
		constexpr double kWindConfirmMaxMismatch = 0.01;
		constexpr uint32_t kWindWindowFrames = 300;     // revocation window
		constexpr double kWindRevokeMismatch = 0.05;
		constexpr float kTimerRateLimit = 1000.0f;      // per second of the raw node timer (Scene.cpp's learner uses the same bound)
		uint32_t windSampledThisFrame = 0;
		uint64_t windTotalMatch = 0, windTotalConsumed = 0, windTotalMismatch = 0;
		uint64_t windWindowMatch = 0, windWindowConsumed = 0, windWindowMismatch = 0;
		uint32_t windWindowFrames = 0;
		bool windConfirmed = false;
		enum class WindState
		{
			Collecting,
			Confirmed,
			SessionMismatch,
			Revoked,
			NoAddresses
		};
		WindState windState = WindState::Collecting;
		double windStateShare = 0.0;
		struct WindExample
		{
			bool set = false;
			float x = 0.0f, y = 0.0f, prevX = 0.0f;
		} windFirstMismatch;
		float frameDtSeconds = 1.0f / 60.0f;
		double lastCloseTime = -1.0;

		// ---- The debug view ----------------------------------------------------------------------------------------
		struct ViewCB
		{
			uint32_t outputSize[2];
			uint32_t renderSize[2];
			float outputToRender[2];
			float fullScalePixels;
			float pad;
		};
		static_assert(sizeof(ViewCB) == 32);
		constexpr float kFullScales[] = { 1.0f, 4.0f, 32.0f };  // render pixels per frame shown fully saturated
		int viewScaleIndex = 1;                                  // not saved

		bool debugView = false;  // not saved: starts off every session
		winrt::com_ptr<ID3D11ComputeShader> viewCS;
		bool viewCSFailed = false;
		std::unique_ptr<ConstantBuffer> viewCB;
		uint32_t viewDrawnFrame = UINT32_MAX;
		std::string viewOffReason = "switched off";

		// ---- The motion-vector texture -------------------------------------------------------------------------------
		DXGI_FORMAT mvFormat = DXGI_FORMAT_UNKNOWN;
		uint32_t mvWidth = 0, mvHeight = 0;

		// ---- The first-move check (opt-in) ---------------------------------------------------------------------------
		bool firstMoveCheck = false;  // not saved: off every session
		struct Record
		{
			float world[13];
			const void* name = nullptr;  // the BSFixedString's data: a reused address with another name starts over
			uint32_t lastFrame = 0;
			uint32_t stillFrames = 0;
		};
		ankerl::unordered_dense::map<const RE::BSGeometry*, Record> records;
		bool recordsReserved = false;
		size_t pruneCursor = 0;
		constexpr size_t kPrunePerFrame = 256;
		constexpr uint32_t kPruneAfterFrames = 300;

		struct MoveEvent
		{
			bool set = false;
			char name[64]{};
			float moved = 0.0f, gap = 0.0f;
			uint32_t stillFrames = 0;
			bool stale = false;
		};
		MoveEvent lastEvent, pendingExample;

		FrameStats building{};
		FrameStats last{};
		uint64_t buildingTsc = 0;
		uint32_t buildingFrame = UINT32_MAX;

		// Session totals (since start-up or "Reset Counts").
		uint64_t totalFirstMoves = 0, totalStale = 0;
		uint32_t maxIdleStale = 0;
		// The rate-limited log.
		uint32_t pendingFirstMoves = 0, pendingStale = 0;
		double lastLogTime = -1.0e9;
		double lastIdleLogTime = -1.0e9;
		uint32_t logLines = 0;
		constexpr uint32_t kMaxLogLines = 300;

		// rdtsc -> microseconds, calibrated against QPC.
		uint64_t calibTsc0 = 0;
		LARGE_INTEGER calibQpc0{};
		double tscPerUs = 0.0;

		double NowSeconds()
		{
			static LARGE_INTEGER freq{};
			if (freq.QuadPart == 0)
				QueryPerformanceFrequency(&freq);
			LARGE_INTEGER now;
			QueryPerformanceCounter(&now);
			return static_cast<double>(now.QuadPart) / static_cast<double>(freq.QuadPart);
		}

		void Calibrate()
		{
			LARGE_INTEGER now;
			QueryPerformanceCounter(&now);
			const uint64_t tsc = __rdtsc();
			if (calibTsc0 == 0) {
				calibTsc0 = tsc;
				calibQpc0 = now;
				return;
			}
			static LARGE_INTEGER freq{};
			if (freq.QuadPart == 0)
				QueryPerformanceFrequency(&freq);
			const double us = static_cast<double>(now.QuadPart - calibQpc0.QuadPart) * 1.0e6 / static_cast<double>(freq.QuadPart);
			if (us > 2.0e5)
				tscPerUs = static_cast<double>(tsc - calibTsc0) / us;
		}

		void ToArray(const RE::NiTransform& a_t, float o_m[13])
		{
			o_m[0] = a_t.translate.x;
			o_m[1] = a_t.translate.y;
			o_m[2] = a_t.translate.z;
			o_m[3] = a_t.scale;
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 3; ++c)
					o_m[4 + r * 3 + c] = a_t.rotate.entry[r][c];
		}

		/// The same tolerances as Scene.cpp's moving test (0.01 units, 1e-4 on scale and rotation).
		bool Differs(const float a[13], const float b[13])
		{
			for (int i = 0; i < 13; ++i)
				if (std::abs(a[i] - b[i]) > (i < 3 ? 0.01f : 1e-4f))
					return true;
			return false;
		}

		float TranslationGap(const float a[13], const float b[13])
		{
			const float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
			return std::sqrt(dx * dx + dy * dy + dz * dz);
		}

		/// The engine copies the timer's bits: equal within float noise.
		bool SameTimer(float a, float b) { return std::abs(a - b) <= 1.0e-6f * std::max(1.0f, std::abs(b)); }

		const char* FormatName(DXGI_FORMAT a_format)
		{
			switch (a_format) {
			case DXGI_FORMAT_R16G16_FLOAT:
				return "R16G16_FLOAT";
			case DXGI_FORMAT_R32G32_FLOAT:
				return "R32G32_FLOAT";
			case DXGI_FORMAT_R16G16_UNORM:
				return "R16G16_UNORM";
			case DXGI_FORMAT_R16G16_SNORM:
				return "R16G16_SNORM";
			case DXGI_FORMAT_R16G16_TYPELESS:
				return "R16G16_TYPELESS";
			case DXGI_FORMAT_R16G16B16A16_FLOAT:
				return "R16G16B16A16_FLOAT";
			case DXGI_FORMAT_UNKNOWN:
				return "unknown";
			default:
				return "other";
			}
		}

		std::string DescribeEvent(const MoveEvent& a_event)
		{
			return std::format("'{}' moved {:.2f} units after {} still frames, the engine's previous transform {} ({:.2f} units from last frame's)", a_event.name,
				a_event.moved, a_event.stillFrames, a_event.stale ? "STALE" : "correct", a_event.gap);
		}

		const char* B3Name(uint8_t a_state)
		{
			switch (a_state) {
			case 1:
				return "ours";
			case 2:
				return "FOREIGN";
			case 3:
				return "none";
			default:
				return "not checked";
			}
		}

		/// Why the new tree-sway path is not running (formatted only when shown, logged or traced).
		std::string WindReason()
		{
			switch (windState) {
			case WindState::NoAddresses:
				return "the engine's leaf-node addresses are unavailable (needs Skyrim SE 1.5.97)";
			case WindState::Collecting:
				return std::format("collecting samples near swaying plants ({} of {} matches, {} other)", windTotalMatch, kWindConfirmMatches, windTotalMismatch);
			case WindState::SessionMismatch:
				return windFirstMismatch.set ?
				           std::format("{:.1f}% of the sampled tree draws had another WindTimers.y (e.g. x {:.4f}, y {:.4f}, last frame's x {:.4f})",
							   windStateShare * 100.0, windFirstMismatch.x, windFirstMismatch.y, windFirstMismatch.prevX) :
				           std::format("{:.1f}% of the sampled tree draws had another WindTimers.y", windStateShare * 100.0);
			case WindState::Revoked:
				return std::format("{:.0f}% of the tree draws sampled in a {}-frame window had a WindTimers.y that was not last frame's timer (re-checked every window)",
					windStateShare * 100.0, kWindWindowFrames);
			default:
				return {};
			}
		}

		/// The WindTimers.y verdict for the frame just closed: first confirmation from the session totals; per 300-frame window a
		/// revocation (> 5% other), and after a revocation a re-confirmation only from a clean window (<= 1% other, some matches).
		void UpdateWindVerdict()
		{
			if (!globals::features::upscaling.settings.motionVectorsTreeSway)
				return;
			if (!RayTracingWind::Available()) {
				windConfirmed = false;
				windState = WindState::NoAddresses;
				return;
			}
			if (++windWindowFrames >= kWindWindowFrames) {
				const uint64_t windowClassified = windWindowMatch + windWindowConsumed + windWindowMismatch;
				const double windowShare = windowClassified ? static_cast<double>(windWindowMismatch) / static_cast<double>(windowClassified) : 0.0;
				if (windowClassified >= 50 && windowShare > kWindRevokeMismatch) {
					if (windConfirmed)
						logger::warn("[MotionVectors] WindTimers.y no longer confirmed: {} of {} sampled tree draws in the last {} frames did not match; the old math runs",
							windWindowMismatch, windowClassified, kWindWindowFrames);
					windConfirmed = false;
					windState = WindState::Revoked;
					windStateShare = windowShare;
				} else if (windState == WindState::Revoked && windowClassified >= 50 && windWindowMatch > 0 && windowShare <= kWindConfirmMaxMismatch) {
					windConfirmed = true;
					windState = WindState::Confirmed;
					logger::info("[MotionVectors] WindTimers.y confirmed again ({} matches, {} taken, {} other in the last {} frames); the new tree-sway path runs",
						windWindowMatch, windWindowConsumed, windWindowMismatch, kWindWindowFrames);
				}
				windWindowMatch = windWindowConsumed = windWindowMismatch = 0;
				windWindowFrames = 0;
			}
			if (windConfirmed || windState == WindState::Revoked)
				return;
			const uint64_t classified = windTotalMatch + windTotalConsumed + windTotalMismatch;
			const double share = classified ? static_cast<double>(windTotalMismatch) / static_cast<double>(classified) : 0.0;
			if (windTotalMatch < kWindConfirmMatches) {
				windState = WindState::Collecting;
			} else if (share > kWindConfirmMaxMismatch) {
				windState = WindState::SessionMismatch;
				windStateShare = share;
			} else {
				windConfirmed = true;
				windState = WindState::Confirmed;
				logger::info("[MotionVectors] WindTimers.y confirmed: {} sampled tree draws had last frame's timer, {} had this frame's (an earlier draw of the plant "
							 "this frame took it: those keep the old math), {} other; the new tree-sway path runs",
					windTotalMatch, windTotalConsumed, windTotalMismatch);
			}
		}

		void PruneRecords(uint32_t a_frame)
		{
			auto& values = records.values();
			size_t checked = 0;
			while (checked < kPrunePerFrame && !values.empty()) {
				if (pruneCursor >= values.size())
					pruneCursor = 0;
				if (a_frame - values[pruneCursor].second.lastFrame > kPruneAfterFrames) {
					const auto key = values[pruneCursor].first;
					records.erase(key);  // the last element moves into pruneCursor: checked next
				} else {
					++pruneCursor;
				}
				++checked;
			}
		}

		void CloseFrame()
		{
			const double now = NowSeconds();
			if (lastCloseTime > 0.0)
				frameDtSeconds = static_cast<float>(std::clamp(now - lastCloseTime, 0.001, 0.25));
			lastCloseTime = now;

			UpdateWindVerdict();
			building.windConfirmed = windConfirmed && globals::features::upscaling.settings.motionVectorsTreeSway;
			windSampledThisFrame = 0;
			if (windNodes.size() > 8192)
				windNodes.clear();

			const uint64_t t0 = firstMoveCheck ? __rdtsc() : 0;
			if (firstMoveCheck) {
				Calibrate();
				const uint32_t frame = globals::state->frameCount;
				PruneRecords(frame);
				totalFirstMoves += building.firstMoves;
				totalStale += building.stalePrevious;
				maxIdleStale = std::max(maxIdleStale, building.idleStale);
				pendingFirstMoves += building.firstMoves;
				pendingStale += building.stalePrevious;
				if (pendingFirstMoves && now - lastLogTime >= 2.0 && logLines < kMaxLogLines) {
					logger::info("[MotionVectors] first move after >= {} still frames: {} object(s), {} with a stale previous transform (engine previousWorld != last frame's world){}{}",
						kStillFrames, pendingFirstMoves, pendingStale, pendingExample.set ? "; e.g. " : "", pendingExample.set ? DescribeEvent(pendingExample) : std::string());
					++logLines;
					lastLogTime = now;
					pendingFirstMoves = pendingStale = 0;
					pendingExample.set = false;
				}
				if (building.idleStale && now - lastIdleLogTime >= 10.0 && logLines < kMaxLogLines) {
					logger::info("[MotionVectors] {} still object(s) drawn this frame with previousWorld != world (of {} tracked)", building.idleStale, records.size());
					++logLines;
					lastIdleLogTime = now;
				}
				if (logLines == kMaxLogLines) {
					logger::info("[MotionVectors] log limit reached ({} lines); the menu and F7 keep counting", kMaxLogLines);
					++logLines;
				}
				building.tracked = static_cast<uint32_t>(records.size());
				buildingTsc += __rdtsc() - t0;
				building.checkUs = tscPerUs > 0.0 ? static_cast<float>(static_cast<double>(buildingTsc) / tscPerUs) : 0.0f;
			} else {
				building.checkUs = -1.0f;
			}
			last = building;
			building = FrameStats{};
			buildingTsc = 0;
			buildingFrame = UINT32_MAX;
		}

		void LogFormat()
		{
			auto& mv = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMOTION_VECTOR];
			if (!mv.texture)
				return;
			D3D11_TEXTURE2D_DESC desc{};
			mv.texture->GetDesc(&desc);
			if (desc.Format == mvFormat && desc.Width == mvWidth && desc.Height == mvHeight)
				return;
			mvFormat = desc.Format;
			mvWidth = desc.Width;
			mvHeight = desc.Height;
			logger::info("[MotionVectors] kMOTION_VECTOR: format {} ({}), {}x{}, {} mip(s), sample count {}", static_cast<int>(desc.Format), FormatName(desc.Format),
				desc.Width, desc.Height, desc.MipLevels, desc.SampleDesc.Count);
		}

		// ---- (54p) The frame's render space (RenderSpace.h): one computation for the debug view and Motion Blur ------------------------
		RenderSpace::Space frameSpace;
		bool frameSpaceSet = false;

		void DrawView()
		{
			if (!debugView) {
				viewOffReason = "switched off";
				return;
			}
			if (globals::game::isVR) {
				viewOffReason = "not available in VR";
				return;
			}
			// With TAA / no upscaler PerformUpscaling does not run, so the motion-vector or scene texture may still be bound for drawing.
			const auto method = globals::features::upscaling.GetUpscaleMethod();
			if (method != Upscaling::UpscaleMethod::kDLSS && method != Upscaling::UpscaleMethod::kFSR) {
				viewOffReason = "needs DLSS or FSR as the upscaler";
				return;
			}
			auto* renderer = globals::game::renderer;
			auto& mv = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMOTION_VECTOR];
			auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
			if (!mv.SRV || !main.UAV) {
				viewOffReason = !mv.SRV ? "the motion-vector texture has no shader view" : "the scene texture has no UAV";
				return;
			}
			if (!viewCB)
				viewCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<ViewCB>());
			if (!viewCS && !viewCSFailed) {
				viewCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data/Shaders/Upscaling/MotionVectorViewCS.hlsl", {}, "cs_5_0")));
				if (!viewCS) {
					viewCSFailed = true;
					logger::warn("[MotionVectors] MotionVectorViewCS.hlsl did not compile; the debug view stays off");
				}
			}
			if (!viewCS) {
				viewOffReason = "its shader did not compile (see the log)";
				return;
			}
			const float2 output = globals::state->screenSize;
			if (output.x < 1.0f || output.y < 1.0f) {
				viewOffReason = "no screen size yet";
				return;
			}
			// (54p) The frame's render space, the same values Motion Blur reads (RenderSpace::MakeShaderConstants).
			const auto space = RenderSpace::MakeShaderConstants(frameSpace);
			const uint32_t outW = frameSpace.outputWidth, outH = frameSpace.outputHeight;
			ViewCB cb{};
			cb.outputSize[0] = outW;
			cb.outputSize[1] = outH;
			cb.renderSize[0] = frameSpace.renderWidth;
			cb.renderSize[1] = frameSpace.renderHeight;
			cb.outputToRender[0] = space.OutputToRender[0];
			cb.outputToRender[1] = space.OutputToRender[1];
			cb.fullScalePixels = kFullScales[std::clamp(viewScaleIndex, 0, 2)];
			viewCB->Update(cb);

			auto* context = globals::d3d::context;
			ID3D11Buffer* cbs[1] = { viewCB->CB() };
			ID3D11ShaderResourceView* srvs[1] = { mv.SRV };
			ID3D11UnorderedAccessView* uavs[1] = { main.UAV };
			context->CSSetConstantBuffers(0, 1, cbs);
			context->CSSetShaderResources(0, 1, srvs);
			context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
			context->CSSetShader(viewCS.get(), nullptr, 0);
			context->Dispatch((outW + 7) / 8, (outH + 7) / 8, 1);
			ID3D11ShaderResourceView* nullSrvs[1]{};
			ID3D11UnorderedAccessView* nullUavs[1]{};
			ID3D11Buffer* nullCb[1]{};
			context->CSSetShaderResources(0, 1, nullSrvs);
			context->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
			context->CSSetConstantBuffers(0, 1, nullCb);
			context->CSSetShader(nullptr, nullptr, 0);
			viewDrawnFrame = globals::state->frameCount;
			viewOffReason.clear();
		}

		/// One sampled TreeAnim draw: classify the engine's WindTimers.y against last frame's .x of the same leaf node.
		void CheckWindTimers(RE::BSGeometry* a_geometry, uint32_t a_frame)
		{
			if (windSampledThisFrame >= kWindSamplesPerFrame)
				return;
			++windSampledThisFrame;
			RE::NiNode* node = RayTracingWind::LeafNodeOf(a_geometry);
			float timers[2];
			if (!node || !RayTracingWind::ReadDrawWindTimers(timers))
				return;
			WindNode& rec = windNodes[node];
			if (rec.frame != a_frame) {
				rec.prevX = rec.x;
				rec.prevFrame = rec.frame;
				rec.x = timers[0];
				rec.frame = a_frame;
			}
			if (rec.prevFrame == UINT32_MAX || rec.prevFrame + 1 != a_frame)
				return;
			const float x = timers[0], y = timers[1], prevX = rec.prevX;
			const float step = x - y;
			const float maxStep = 6.0f * kTimerRateLimit * frameDtSeconds;
			const bool plausible = std::isfinite(step) && step >= 0.0f && step <= maxStep;
			if (SameTimer(y, prevX) && plausible) {
				++building.windMatch;
				++windTotalMatch;
				++windWindowMatch;
			} else if (SameTimer(y, x) && !SameTimer(x, prevX)) {
				++building.windConsumed;
				++windTotalConsumed;
				++windWindowConsumed;
			} else {
				++building.windMismatch;
				++windTotalMismatch;
				++windWindowMismatch;
				if (!windFirstMismatch.set) {
					windFirstMismatch = WindExample{ true, x, y, prevX };
					logger::info("[MotionVectors] WindTimers.y check: first unexpected value on '{}': x {:.5f}, y {:.5f}, last frame's x {:.5f}", a_geometry->name.c_str(),
						x, y, prevX);
				}
			}
		}
	}

	void BindVertexConstants(ID3D11DeviceContext* a_context)
	{
		if (vertexCBFailed || !a_context)
			return;
		if (!vertexCB) {
			try {
				vertexCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<VertexSwitchesCB>());
			} catch (...) {
				vertexCBFailed = true;
				logger::error("[MotionVectors] could not create the vertex-stage switch buffer; wind-swayed foliage keeps the old math (nothing bound reads as 0)");
				return;
			}
			logger::info("[MotionVectors] vertex-stage switch buffer created (VS b{}, 16 bytes)", kVertexSlot);
		}
		const uint32_t value = globals::features::upscaling.settings.motionVectorsTreeSway && windConfirmed ? 1u : 0u;
		if (value != vertexCBValue) {
			VertexSwitchesCB data{};
			data.treeSwayUsePrevious = value;
			vertexCB->Update(data);
			vertexCBValue = value;
		}
		ID3D11Buffer* buffers[1] = { vertexCB->CB() };
		a_context->VSSetConstantBuffers(kVertexSlot, 1, buffers);
		vertexBindFrame = globals::state->frameCount;
	}

	void OnLightingGeometry(uint32_t a_rawTechnique, RE::BSGeometry* a_geometry)
	{
		const uint32_t frame = globals::state->frameCount;
		if (buildingFrame != frame) {
			// A frame whose post-processing never ran (menus): start over without counting.
			if (buildingFrame != UINT32_MAX) {
				building = FrameStats{};
				buildingTsc = 0;
				windSampledThisFrame = 0;
			}
			buildingFrame = frame;
		}
		if (((a_rawTechnique >> 24) & 0x3F) == static_cast<uint32_t>(SIE::ShaderCache::LightingShaderTechniques::TreeAnim)) {
			++building.treeAnimDraws;
			if (b3CheckedFrame != frame) {
				// VS b3 as the tree-anim vertex shader will see it (a foreign buffer there would decide old / new for us).
				b3CheckedFrame = frame;
				ID3D11Buffer* bound = nullptr;
				globals::d3d::context->VSGetConstantBuffers(kVertexSlot, 1, &bound);
				building.vsB3 = bound == nullptr ? 3 : (vertexCB && bound == vertexCB->CB() ? 1 : 2);
				if (bound)
					bound->Release();
				if (building.vsB3 != 1)
					++b3MismatchFrames;
			}
			if (globals::features::upscaling.settings.motionVectorsTreeSway && a_geometry)
				CheckWindTimers(a_geometry, frame);
		}
		// Skinned shapes take their previous position from the previous bones, not from previousWorld: not checked.
		if (!firstMoveCheck || !a_geometry || a_geometry->GetGeometryRuntimeData().skinInstance)
			return;
		const uint64_t t0 = __rdtsc();
		if (!recordsReserved) {
			records.reserve(16384);
			recordsReserved = true;
		}
		auto [it, inserted] = records.try_emplace(a_geometry);
		Record& rec = it->second;
		const void* name = a_geometry->name.data();
		if (!inserted && rec.lastFrame == frame) {
			buildingTsc += __rdtsc() - t0;
			return;
		}
		float now[13];
		ToArray(a_geometry->world, now);
		if (inserted || rec.name != name || rec.lastFrame + 1 != frame) {
			std::copy_n(now, 13, rec.world);
			rec.name = name;
			rec.stillFrames = 0;
			rec.lastFrame = frame;
			buildingTsc += __rdtsc() - t0;
			return;
		}
		float prev[13];
		ToArray(a_geometry->previousWorld, prev);
		if (Differs(now, rec.world)) {
			if (rec.stillFrames >= kStillFrames) {
				++building.firstMoves;
				const bool stale = Differs(prev, rec.world);
				if (stale)
					++building.stalePrevious;
				// Raw values only (formatted when shown or logged).
				MoveEvent event;
				event.set = true;
				strncpy_s(event.name, a_geometry->name.c_str() ? a_geometry->name.c_str() : "?", _TRUNCATE);
				event.moved = TranslationGap(now, rec.world);
				event.gap = TranslationGap(prev, rec.world);
				event.stillFrames = rec.stillFrames;
				event.stale = stale;
				lastEvent = event;
				if (!pendingExample.set || (stale && !pendingExample.stale))
					pendingExample = event;
			}
			rec.stillFrames = 0;
		} else {
			if (rec.stillFrames < UINT32_MAX)
				++rec.stillFrames;
			if (rec.stillFrames >= kStillFrames && Differs(prev, now))
				++building.idleStale;
		}
		std::copy_n(now, 13, rec.world);
		rec.lastFrame = frame;
		buildingTsc += __rdtsc() - t0;
	}

	void OnBeforePostProcessing(float2 a_renderSize)
	{
		LogFormat();
		// (54p) The one render-space computation of the frame (RenderSpace.h): the debug view below and Motion Blur read it.
		const float2 screen = globals::state->screenSize;
		frameSpace = RenderSpace::Compute(screen.x, screen.y, a_renderSize.x, a_renderSize.y, mvWidth, mvHeight);
		frameSpaceSet = screen.x >= 1.0f && screen.y >= 1.0f;
		CloseFrame();
		DrawView();
	}

	std::optional<RenderSpace::Space> FrameRenderSpace()
	{
		if (!frameSpaceSet)
			return std::nullopt;
		return frameSpace;
	}

	void ClearShaderCache()
	{
		viewCS = nullptr;
		viewCSFailed = false;
	}

	void DrawSwitches()
	{
		auto& upscaling = globals::features::upscaling;
		auto& s = upscaling.settings;
		ImGui::SeparatorText("Motion Vectors (A/B)");

		// Alphabetical: "Motion Vectors: Dilation", then "Wind-Swayed Foliage: ...".
		static constexpr const char* kDilation[] = { "Engine Dilation (old)", "DLSS Internal Dilation (new)" };
		int dilation = s.motionVectorsDLSSInternalDilation ? 1 : 0;
		if (ImGui::Combo("Motion Vectors: Dilation", &dilation, kDilation, IM_ARRAYSIZE(kDilation)))
			s.motionVectorsDLSSInternalDilation = dilation == 1;
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted("What DLSS Super Resolution and Ray Reconstruction get as motion vectors.");
			ImGui::TextUnformatted("Engine Dilation (old): for far pixels each vector is replaced by the longest closer one within 2 pixels (as before).");
			ImGui::TextUnformatted("DLSS Internal Dilation (new): the game's vectors as they are; DLSS dilates them itself (NVIDIA's DLSS guide).");
			ImGui::TextUnformatted("DLSS frame generation gets the game's raw vectors either way; FSR frame generation reads this field.");
		}
		{
			const auto method = upscaling.GetUpscaleMethod();
			if (method != Upscaling::UpscaleMethod::kDLSS)
				ImGui::TextDisabled("  No effect now: the upscaler is not DLSS (only DLSS reads this field).");
			else
				ImGui::TextDisabled("  In effect: %s gets the %s field.", upscaling.RRRunning() ? "DLSS Ray Reconstruction" : "DLSS Super Resolution",
					s.motionVectorsDLSSInternalDilation ? "undilated" : "engine-dilated");
		}

		ImGui::Checkbox("Wind-Swayed Foliage: Sway in Motion Vectors", &s.motionVectorsTreeSway);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted("On (new): leaves and branches that sway in the wind report their sway in the motion vectors,");
			ImGui::TextUnformatted("so DLSS, frame generation, TAA and the denoisers follow the leaves instead of smearing them.");
			ImGui::TextUnformatted("It takes effect only once the game's previous wind timer has been checked this session (near swaying plants).");
			ImGui::TextUnformatted("Off (old): only the camera's motion is reported for swaying foliage (the behaviour before 54a).");
		}
		const FrameStats l = last;
		if (vertexBindFrame == UINT32_MAX)
			ImGui::TextDisabled("  Not running yet: no frame rendered.");
		else if (!s.motionVectorsTreeSway)
			ImGui::TextDisabled("  Off: the old math runs.");
		else if (!windConfirmed)
			ImGui::TextDisabled("  Old math in effect: WindTimers.y not confirmed: %s.", WindReason().c_str());
		else
			ImGui::TextDisabled("  Running: new path.");
		ImGui::TextDisabled("  WindTimers.y check (session): %llu last frame's timer, %llu already taken this frame (old math), %llu other; this frame %u / %u / %u.",
			static_cast<unsigned long long>(windTotalMatch), static_cast<unsigned long long>(windTotalConsumed), static_cast<unsigned long long>(windTotalMismatch),
			l.windMatch, l.windConsumed, l.windMismatch);
		ImGui::TextDisabled("  VS b3 at the tree draws: %s (frames not ours: %llu); %u wind-swayed draws last frame.", B3Name(l.vsB3),
			static_cast<unsigned long long>(b3MismatchFrames), l.treeAnimDraws);
	}

	void DrawDiagnostics()
	{
		// Alphabetical: "Debug View: Motion Vectors (Game)" (+ its scale), "Idle Objects: First-Move Check", "Motion-Vector Texture".
		ImGui::Checkbox("Debug View: Motion Vectors (Game)", &debugView);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted("Replaces the picture with the game's raw motion vectors of this frame (kMOTION_VECTOR: what TAA and DLSS frame");
			ImGui::TextUnformatted("generation get; with Engine Dilation (old) DLSS Super Resolution / Ray Reconstruction get a dilated copy of it).");
			ImGui::TextUnformatted("Grey = not moving on screen; colour = moving: the hue is the direction, the stronger the colour the faster");
			ImGui::TextUnformatted("(full colour at the scale below). White = an invalid vector. Needs DLSS or FSR. Set it, close the menu, then look.");
		}
		static constexpr const char* kScales[] = { "1 pixel per frame", "4 pixels per frame", "32 pixels per frame" };
		ImGui::Combo("Debug View: Full Colour At", &viewScaleIndex, kScales, IM_ARRAYSIZE(kScales));
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted("Motion (render pixels per frame) shown in full colour. 1 pixel for swaying leaves, 32 for turning the camera.");
		if (debugView) {
			if (!viewOffReason.empty())
				ImGui::TextDisabled("  Not drawn: %s.", viewOffReason.c_str());
			else
				ImGui::TextDisabled("  Drawn (frame %u), after upscaling and before post-processing.", viewDrawnFrame);
		}

		ImGui::Checkbox("Idle Objects: First-Move Check", &firstMoveCheck);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted("Counts objects that start moving after standing still for 30 drawn frames (a door, a pushed prop),");
			ImGui::TextUnformatted("and how many of them had a stale 'previous position' in the game (which gives one wrong motion vector).");
			ImGui::TextUnformatted("Works with Ray Tracing on or off. Also in the log (at most every 2 s) and in F7 traces. Off by default (costs CPU time).");
		}
		if (firstMoveCheck) {
			const FrameStats l = last;
			ImGui::TextDisabled("  Running: %u objects tracked, check %.0f us per frame (pruning included).", l.tracked, std::max(l.checkUs, 0.0f));
			ImGui::TextDisabled("  First moves: %llu, of them with a stale previous transform: %llu.", static_cast<unsigned long long>(totalFirstMoves),
				static_cast<unsigned long long>(totalStale));
			ImGui::TextDisabled("  Still objects drawn with previous != current: %u now (most in one frame: %u).", l.idleStale, maxIdleStale);
			if (lastEvent.set)
				ImGui::TextDisabled("  Last: %s.", DescribeEvent(lastEvent).c_str());
			if (ImGui::SmallButton("Reset Counts")) {
				totalFirstMoves = totalStale = 0;
				maxIdleStale = 0;
				lastEvent.set = false;
			}
		} else {
			ImGui::TextDisabled("  Not running: switched off.");
		}

		if (mvFormat == DXGI_FORMAT_UNKNOWN && mvWidth == 0)
			ImGui::TextDisabled("Motion-Vector Texture: not seen yet.");
		else
			ImGui::TextDisabled("Motion-Vector Texture: %s (%d), %ux%u.", FormatName(mvFormat), static_cast<int>(mvFormat), mvWidth, mvHeight);
		ImGui::Separator();
	}

	FrameStats LastFrame()
	{
		return last;
	}

	std::string DescribeForTrace()
	{
		const auto& s = globals::features::upscaling.settings;
		return std::format("motion vectors: kMOTION_VECTOR {} ({}) {}x{}; wind-swayed foliage sway in vectors {} ({}; WindTimers.y session {} match / {} taken / {} other); "
						   "DLSS dilation {}; first-move check {}; debug view {}",
			FormatName(mvFormat), static_cast<int>(mvFormat), mvWidth, mvHeight, s.motionVectorsTreeSway ? "on" : "off (old)",
			!s.motionVectorsTreeSway ? "old math" : (windConfirmed ? "new path running" : "old math, not confirmed: " + WindReason()), windTotalMatch, windTotalConsumed,
			windTotalMismatch, s.motionVectorsDLSSInternalDilation ? "DLSS internal (new)" : "engine (old)", firstMoveCheck ? "on" : "off", debugView ? "on" : "off");
	}
}
