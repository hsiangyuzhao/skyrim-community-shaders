#include "MotionVectors.h"

#include "Deferred.h"
#include "Features/Upscaling.h"
#include "ShaderCache.h"
#include "State.h"
#include "Util.h"

#include <intrin.h>
#include <unordered_map>

namespace MotionVectors
{
	namespace
	{
		// ---- The vertex-stage switch (Lighting.hlsl TREE_ANIM, VS b3) ------------------------------------------------
		struct VertexSwitchesCB
		{
			uint32_t treeSwayCurrentInPrevious = 0;  // 1 = old (this frame's sway in the previous position)
			uint32_t pad[3]{};
		};
		static_assert(sizeof(VertexSwitchesCB) == 16);
		constexpr UINT kVertexSlot = 3;  // free in every Lighting vertex shader (engine: b0-b2, b9, b10, b12, VR b13)

		std::unique_ptr<ConstantBuffer> vertexCB;
		bool vertexCBFailed = false;
		uint32_t vertexCBValue = UINT32_MAX;  // what the buffer holds (UINT32_MAX = never written)
		uint32_t vertexBindFrame = UINT32_MAX;
		uint64_t vertexBinds = 0;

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
		constexpr float kFullScalePixels = 32.0f;  // render pixels per frame shown fully saturated

		bool debugView = false;  // not saved: starts off every session
		winrt::com_ptr<ID3D11ComputeShader> viewCS;
		bool viewCSFailed = false;
		std::unique_ptr<ConstantBuffer> viewCB;
		uint32_t viewDrawnFrame = UINT32_MAX;
		std::string viewOffReason = "switched off";

		// ---- The motion-vector texture -------------------------------------------------------------------------------
		DXGI_FORMAT mvFormat = DXGI_FORMAT_UNKNOWN;
		uint32_t mvWidth = 0, mvHeight = 0;

		// ---- The first-move check ------------------------------------------------------------------------------------
		bool firstMoveCheck = true;  // not saved: on every session (cost shown next to it)
		struct Record
		{
			float world[13];
			float lastPrevGap = 0.0f;
			const void* name = nullptr;  // the BSFixedString's data: a reused address with another name starts over
			uint32_t lastFrame = 0;
			uint32_t stillFrames = 0;
		};
		std::unordered_map<const RE::BSGeometry*, Record> records;
		uint32_t lastPruneFrame = 0;

		FrameStats building{};
		FrameStats last{};
		uint64_t buildingTsc = 0;
		uint32_t buildingFrame = UINT32_MAX;

		// Session totals (since start-up or "Reset Counts").
		uint64_t totalFirstMoves = 0, totalStale = 0;
		uint32_t maxIdleStale = 0;
		std::string lastEvent;
		double lastEventTime = -1.0;
		// The rate-limited log.
		uint32_t pendingFirstMoves = 0, pendingStale = 0;
		std::string pendingExample;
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

		void CloseFrame()
		{
			if (buildingFrame == UINT32_MAX && !firstMoveCheck) {
				last = FrameStats{};
				return;
			}
			Calibrate();
			building.tracked = static_cast<uint32_t>(records.size());
			building.checkUs = firstMoveCheck ? (tscPerUs > 0.0 ? static_cast<float>(static_cast<double>(buildingTsc) / tscPerUs) : 0.0f) : -1.0f;
			last = building;
			totalFirstMoves += building.firstMoves;
			totalStale += building.stalePrevious;
			maxIdleStale = std::max(maxIdleStale, building.idleStale);
			pendingFirstMoves += building.firstMoves;
			pendingStale += building.stalePrevious;

			const double now = NowSeconds();
			if (pendingFirstMoves && now - lastLogTime >= 2.0 && logLines < kMaxLogLines) {
				logger::info("[MotionVectors] first move after >= {} still frames: {} object(s), {} with a stale previous transform (engine previousWorld != last frame's world){}{}",
					kStillFrames, pendingFirstMoves, pendingStale, pendingExample.empty() ? "" : "; e.g. ", pendingExample);
				++logLines;
				lastLogTime = now;
				pendingFirstMoves = pendingStale = 0;
				pendingExample.clear();
			}
			if (building.idleStale && now - lastIdleLogTime >= 10.0 && logLines < kMaxLogLines) {
				logger::info("[MotionVectors] {} still object(s) drawn this frame with previousWorld != world (a constant false motion vector)", building.idleStale);
				++logLines;
				lastIdleLogTime = now;
			}
			if (logLines == kMaxLogLines) {
				logger::info("[MotionVectors] log limit reached ({} lines); the menu and F7 keep counting", kMaxLogLines);
				++logLines;
			}

			// Records not drawn for 300 frames go (every 600 frames).
			const uint32_t frame = globals::state->frameCount;
			if (frame - lastPruneFrame >= 600) {
				lastPruneFrame = frame;
				std::erase_if(records, [frame](const auto& a_item) { return frame - a_item.second.lastFrame > 300; });
			}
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

		void DrawView(float2 a_renderSize)
		{
			if (!debugView) {
				viewOffReason = "switched off";
				return;
			}
			if (globals::game::isVR) {
				viewOffReason = "not available in VR";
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
			const uint32_t outW = static_cast<uint32_t>(output.x), outH = static_cast<uint32_t>(output.y);
			const uint32_t renW = std::max(1u, static_cast<uint32_t>(a_renderSize.x)), renH = std::max(1u, static_cast<uint32_t>(a_renderSize.y));
			if (!outW || !outH) {
				viewOffReason = "no screen size yet";
				return;
			}
			ViewCB cb{};
			cb.outputSize[0] = outW;
			cb.outputSize[1] = outH;
			cb.renderSize[0] = std::min(renW, mvWidth ? mvWidth : renW);
			cb.renderSize[1] = std::min(renH, mvHeight ? mvHeight : renH);
			cb.outputToRender[0] = static_cast<float>(cb.renderSize[0]) / static_cast<float>(outW);
			cb.outputToRender[1] = static_cast<float>(cb.renderSize[1]) / static_cast<float>(outH);
			cb.fullScalePixels = kFullScalePixels;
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
				logger::error("[MotionVectors] could not create the vertex-stage switch buffer; wind-swayed foliage keeps the new path (nothing bound reads as 0)");
				return;
			}
			logger::info("[MotionVectors] vertex-stage switch buffer created (VS b{}, 16 bytes)", kVertexSlot);
		}
		const uint32_t value = globals::features::upscaling.settings.motionVectorsTreeSway ? 0u : 1u;
		if (value != vertexCBValue) {
			VertexSwitchesCB data{};
			data.treeSwayCurrentInPrevious = value;
			vertexCB->Update(data);
			vertexCBValue = value;
		}
		ID3D11Buffer* buffers[1] = { vertexCB->CB() };
		a_context->VSSetConstantBuffers(kVertexSlot, 1, buffers);
		vertexBindFrame = globals::state->frameCount;
		++vertexBinds;
	}

	void OnLightingGeometry(uint32_t a_rawTechnique, const RE::BSGeometry* a_geometry)
	{
		const uint32_t frame = globals::state->frameCount;
		if (buildingFrame != frame) {
			// A frame whose post-processing never ran (menus): start over without counting.
			if (buildingFrame != UINT32_MAX) {
				building = FrameStats{};
				buildingTsc = 0;
			}
			buildingFrame = frame;
		}
		if (((a_rawTechnique >> 24) & 0x3F) == static_cast<uint32_t>(SIE::ShaderCache::LightingShaderTechniques::TreeAnim))
			++building.treeAnimDraws;
		// Skinned shapes take their previous position from the previous bones, not from previousWorld: not checked.
		if (!firstMoveCheck || !a_geometry || a_geometry->GetGeometryRuntimeData().skinInstance)
			return;
		const uint64_t t0 = __rdtsc();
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
				const float moved = TranslationGap(now, rec.world);
				const float gap = TranslationGap(prev, rec.world);
				if (pendingExample.empty() || (stale && pendingExample.find("stale") == std::string::npos)) {
					pendingExample = std::format("'{}' moved {:.2f} units after {} still frames, previous transform {} ({:.2f} units from last frame's)",
						a_geometry->name.c_str(), moved, rec.stillFrames, stale ? "stale" : "correct", gap);
				}
				lastEvent = std::format("'{}': moved {:.2f} units after {} still frames; the engine's previous transform was {} ({:.2f} units off)", a_geometry->name.c_str(),
					moved, rec.stillFrames, stale ? "STALE" : "correct", gap);
				lastEventTime = NowSeconds();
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
		CloseFrame();
		DrawView(a_renderSize);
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
			ImGui::TextUnformatted("Frame generation (DLSS-G) gets the game's raw vectors either way.");
		}
		{
			const auto method = upscaling.GetUpscaleMethod();
			if (method != Upscaling::UpscaleMethod::kDLSS)
				ImGui::TextDisabled("  No effect now: the upscaler is not DLSS (only DLSS reads this field).");
			else
				ImGui::TextDisabled("  In effect: %s gets the %s field.", upscaling.settings.enableDLSSRR ? "DLSS Ray Reconstruction" : "DLSS Super Resolution",
					s.motionVectorsDLSSInternalDilation ? "undilated" : "engine-dilated");
		}

		ImGui::Checkbox("Wind-Swayed Foliage: Sway in Motion Vectors", &s.motionVectorsTreeSway);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted("On (new): leaves and branches that sway in the wind report their sway in the motion vectors,");
			ImGui::TextUnformatted("so DLSS, frame generation, TAA and the denoisers follow the leaves instead of smearing them.");
			ImGui::TextUnformatted("Off (old): only the camera's motion is reported for swaying foliage (the behaviour before 54a).");
		}
		if (vertexBindFrame == UINT32_MAX)
			ImGui::TextDisabled("  Not running yet: no frame rendered.");
		else
			ImGui::TextDisabled("  Running: %s path, bound to the vertex stage (frame %u); %u wind-swayed draws read it in the last frame.",
				s.motionVectorsTreeSway ? "new" : "old", vertexBindFrame, last.treeAnimDraws);
	}

	void DrawDiagnostics()
	{
		// Alphabetical: "Debug View: Motion Vectors (Game)", "Idle Objects: First-Move Check", "Motion-Vector Texture".
		ImGui::Checkbox("Debug View: Motion Vectors (Game)", &debugView);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted("Replaces the picture with the game's motion vectors of this frame (what DLSS, frame generation and TAA get).");
			ImGui::TextUnformatted("Grey = not moving on screen; colour = moving: the hue is the direction, the stronger the colour the faster");
			ImGui::TextUnformatted("(full colour at 32 render pixels per frame). White = an invalid vector. Set it, close the menu, then move.");
		}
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
			ImGui::TextUnformatted("Works with Ray Tracing on or off. Also in the log (at most every 2 s) and in F7 traces.");
		}
		if (firstMoveCheck) {
			const FrameStats l = last;
			ImGui::TextDisabled("  Running: %u objects tracked, check %.0f us per frame.", l.tracked, std::max(l.checkUs, 0.0f));
			ImGui::TextDisabled("  First moves: %llu, of them with a stale previous transform: %llu.", static_cast<unsigned long long>(totalFirstMoves),
				static_cast<unsigned long long>(totalStale));
			ImGui::TextDisabled("  Still objects drawn with previous != current: %u now (most in one frame: %u).", l.idleStale, maxIdleStale);
			if (!lastEvent.empty())
				ImGui::TextDisabled("  Last: %s, %.0f s ago.", lastEvent.c_str(), NowSeconds() - lastEventTime);
			if (ImGui::SmallButton("Reset Counts")) {
				totalFirstMoves = totalStale = 0;
				maxIdleStale = 0;
				lastEvent.clear();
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
		return std::format("motion vectors: kMOTION_VECTOR {} ({}) {}x{}; wind-swayed foliage sway in vectors {} ({} draws last frame); DLSS dilation {}; "
						   "first-move check {}; debug view {}",
			FormatName(mvFormat), static_cast<int>(mvFormat), mvWidth, mvHeight, s.motionVectorsTreeSway ? "new (on)" : "old (off)", last.treeAnimDraws,
			s.motionVectorsDLSSInternalDilation ? "DLSS internal (new)" : "engine (old)", firstMoveCheck ? "on" : "off", debugView ? "on" : "off");
	}
}
