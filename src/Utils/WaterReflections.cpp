// (52f) Water reflections: fogged cubemap fallback (E) and the SSRT tracer in the engine's water SSR slot (A).
// (52g) The fog redone: every reflected colour gets the fog it has on screen (Common/WaterReflectionFog.hlsli).
// See WaterReflections.h, specs/spec-batch52f.md and specs/spec-batch52g.md.
#include "Utils/WaterReflections.h"

#include <array>
#include <d3d11_1.h>
#include <format>
#include <imgui.h>
#include <string>

#include "Buffer.h"
#include "Deferred.h"
#include "Features/DynamicCubemaps.h"
#include "Features/ScreenSpaceRayTracing.h"
#include "Globals.h"
#include "State.h"
#include "Utils/Batch39Engine.h"
#include "ShaderCache.h"
#include "Util.h"
#include "Utils/UI.h"

namespace WaterReflections
{
	namespace
	{
		// Mirrors WaterSSRTParams (ISReflectionsRayTracing.hlsl, t103).
		struct WaterSSRTParamsGPU
		{
			uint32_t Active = 0;
			uint32_t MaxMips = 0;
			uint32_t MaxSteps = 0;
			float Thickness = 0.0f;
			bool operator==(const WaterSSRTParamsGPU&) const = default;
		};
		static_assert(sizeof(WaterSSRTParamsGPU) == 16);

		// Shader registers of the SSRT tracer's inputs (ISReflectionsRayTracing.hlsl). Above the engine's 16 tracked slots.
		constexpr uint32_t kSlotNormalRoughness = 98;  // + 99: the Hi-Z (Screen Space Ray Tracing's own PS slot for it)
		constexpr uint32_t kSlotParams = 103;
		// (52g) Fog in Water Reflections (Common/WaterReflectionFog.hlsli): t112 Dynamic Cubemaps' reflections capture positions,
		// t113 the copy of ISSAOComposite's fog constants, t114 WaterReflectionFogParamsGPU. Water draws and the water SSR draw only.
		constexpr uint32_t kSlotFogInputs = 112;
		constexpr uint32_t kFogInputCount = 3;
		// ISSAOComposite's PerGeometry (PS b2): FogParam, FogNearColor, FogFarColor, CameraNearFar = the first 64 bytes.
		constexpr uint32_t kCompositeFogBytes = 64;

		// Mirrors WaterReflectionFog::ParamsData (Common/WaterReflectionFog.hlsli, t114).
		struct WaterReflectionFogParamsGPU
		{
			float CaptureOffset[4] = { 0.0f, 0.0f, 0.0f, 0.0f };  // camera eye now - the reflections capture's eye
			uint32_t Flags = 0;                                    // 1 fog copy valid, 2 positions valid, 4 engine cubemap: sky only
			uint32_t Pad[3] = { 0, 0, 0 };
			bool operator==(const WaterReflectionFogParamsGPU&) const = default;
		};
		static_assert(sizeof(WaterReflectionFogParamsGPU) == 32);
		// Traversal iterations of a water mirror ray (the vanilla tracer: 64 steps + 6 bisections).
		constexpr uint32_t kMaxSteps = 64;

		enum class ISKind : uint8_t
		{
			Other,
			Reflections,   // BSImagespaceShaderReflectionsRayTracing (the water SSR)
			SAOComposite,  // BSImagespaceShaderISSAOComposite* (the deferred fog)
		};

		std::unique_ptr<StructuredBuffer> g_params;
		WaterSSRTParamsGPU g_paramsUploaded{};
		bool g_paramsValid = false;
		bool g_isBound = false;  // t98 / t99 / t103 bound for the water SSR draw, released on the next draw

		// (52g) Fog in Water Reflections inputs.
		winrt::com_ptr<ID3D11Buffer> g_compositeFog;  // 64 bytes, GPU copy of ISSAOComposite's PS b2 head
		winrt::com_ptr<ID3D11ShaderResourceView> g_compositeFogSRV;
		bool g_compositeFogFailed = false;
		uint32_t g_compositeFogFrame = UINT32_MAX;  // frame of the last copy
		winrt::com_ptr<ID3D11DeviceContext1> g_context1;
		bool g_context1Queried = false;
		std::unique_ptr<StructuredBuffer> g_fogParams;
		WaterReflectionFogParamsGPU g_fogParamsUploaded{};
		bool g_fogParamsValid = false;
		bool g_fogBound = false;  // t112-t114 bound (water draws / the water SSR draw), released on the next other draw

		const RE::BSShader* g_reflectionsShader = nullptr;
		std::array<const RE::BSShader*, 3> g_saoShaders{};
		std::array<const RE::BSShader*, 32> g_otherShaders{};
		uint32_t g_otherCount = 0;

		// The engine bound a blurred SSR texture (Water t10) on the main water pass of the last frame that drew one.
		bool g_blurValid = false;
		uint32_t g_blurCheckedFrame = UINT32_MAX;

		// One-time diagnostics (open questions 1 / 2 of reviews/research-water-ssr-2026-12.md).
		bool g_loggedBindings = false;
		bool g_loggedWaterBindings = false;
		bool g_loggedOrder = false;
		uint32_t g_orderFrame = UINT32_MAX;
		uint32_t g_ordinal = 0;
		int64_t g_ordEndDeferred = -1, g_ordSAO = -1, g_ordSSR = -1, g_ordWaterStencil = -1, g_ordWaterMain = -1;
		uint32_t g_orderFramesSeen = 0;

		void BeginFrameIfNeeded()
		{
			const uint32_t frame = globals::state->frameCount;
			if (frame == g_orderFrame)
				return;
			g_orderFrame = frame;
			g_ordinal = 0;
			g_ordEndDeferred = g_ordSAO = g_ordSSR = g_ordWaterStencil = g_ordWaterMain = -1;
		}

		ISKind Classify(const RE::BSShader* a_shader)
		{
			if (a_shader == g_reflectionsShader)
				return ISKind::Reflections;
			for (auto* s : g_saoShaders)
				if (s && s == a_shader)
					return ISKind::SAOComposite;
			for (uint32_t i = 0; i < g_otherCount; ++i)
				if (g_otherShaders[i] == a_shader)
					return ISKind::Other;
			const auto* is = static_cast<const RE::BSImagespaceShader*>(a_shader);
			const std::string_view name = is->name ? std::string_view(is->name) : std::string_view();
			if (name == "BSImagespaceShaderReflectionsRayTracing") {
				g_reflectionsShader = a_shader;
				return ISKind::Reflections;
			}
			if (name.starts_with("BSImagespaceShaderISSAOComposite")) {
				for (auto& s : g_saoShaders) {
					if (!s) {
						s = a_shader;
						break;
					}
				}
				return ISKind::SAOComposite;
			}
			if (g_otherCount < g_otherShaders.size())
				g_otherShaders[g_otherCount++] = a_shader;
			return ISKind::Other;
		}

		std::string DescribeSRV(ID3D11ShaderResourceView* a_srv)
		{
			if (!a_srv)
				return "null";
			std::string who = "unknown";
			auto renderer = globals::game::renderer;
			auto& rt = renderer->GetRuntimeData().renderTargets;
			for (uint32_t i = 0; i < RE::RENDER_TARGETS::kTOTAL; ++i) {
				if (rt[i].SRV == a_srv || rt[i].SRVCopy == a_srv) {
					who = std::format("render target {} ({}){}", i, magic_enum::enum_name(static_cast<RE::RENDER_TARGETS::RENDER_TARGET>(i)), rt[i].SRVCopy == a_srv ? " copy" : "");
					break;
				}
			}
			auto& ds = renderer->GetDepthStencilData().depthStencils;
			for (uint32_t i = 0; i < RE::RENDER_TARGETS_DEPTHSTENCIL::kTOTAL; ++i) {
				if (ds[i].depthSRV == a_srv || ds[i].stencilSRV == a_srv) {
					who = std::format("depth stencil {} ({}){}", i, magic_enum::enum_name(static_cast<RE::RENDER_TARGETS_DEPTHSTENCIL::RENDER_TARGET_DEPTHSTENCIL>(i)), ds[i].stencilSRV == a_srv ? " stencil" : "");
					break;
				}
			}
			std::string desc;
			winrt::com_ptr<ID3D11Resource> resource;
			a_srv->GetResource(resource.put());
			if (auto tex = resource.try_as<ID3D11Texture2D>()) {
				D3D11_TEXTURE2D_DESC d{};
				tex->GetDesc(&d);
				desc = std::format("{}x{} format {} mips {}", d.Width, d.Height, static_cast<int>(d.Format), d.MipLevels);
			}
			return who + ", " + desc;
		}

		std::string DescribeRTV(ID3D11RenderTargetView* a_rtv)
		{
			if (!a_rtv)
				return "null";
			std::string who = "unknown";
			auto& rt = globals::game::renderer->GetRuntimeData().renderTargets;
			for (uint32_t i = 0; i < RE::RENDER_TARGETS::kTOTAL; ++i) {
				if (rt[i].RTV == a_rtv) {
					who = std::format("render target {} ({})", i, magic_enum::enum_name(static_cast<RE::RENDER_TARGETS::RENDER_TARGET>(i)));
					break;
				}
			}
			std::string desc;
			winrt::com_ptr<ID3D11Resource> resource;
			a_rtv->GetResource(resource.put());
			if (auto tex = resource.try_as<ID3D11Texture2D>()) {
				D3D11_TEXTURE2D_DESC d{};
				tex->GetDesc(&d);
				desc = std::format("{}x{} format {}", d.Width, d.Height, static_cast<int>(d.Format));
			}
			return who + ", " + desc;
		}

		void LogReflectionsBindings(ID3D11DeviceContext* a_context)
		{
			g_loggedBindings = true;
			std::array<ID3D11ShaderResourceView*, 4> srvs{};
			a_context->PSGetShaderResources(0, 4, srvs.data());
			ID3D11RenderTargetView* rtv = nullptr;
			a_context->OMGetRenderTargets(1, &rtv, nullptr);
			D3D11_VIEWPORT vp{};
			UINT vpCount = 1;
			a_context->RSGetViewports(&vpCount, &vp);
			static constexpr const char* kNames[4] = { "t0 NormalTex", "t1 ColorTex", "t2 DepthTex", "t3 AlphaTex" };
			logger::info("[52f water SSR] ISReflectionsRayTracing bindings (logged once):");
			for (uint32_t i = 0; i < 4; ++i) {
				logger::info("[52f water SSR]   {}: {}", kNames[i], DescribeSRV(srvs[i]));
				if (srvs[i])
					srvs[i]->Release();
			}
			logger::info("[52f water SSR]   output RT0: {}; viewport {}x{}", DescribeRTV(rtv), vp.Width, vp.Height);
			if (rtv)
				rtv->Release();
			auto& ssrt = globals::features::screenSpaceRayTracing;
			logger::info("[52f water SSR]   SSRT tracer available {}, Hi-Z built this frame {}, render size {}x{}", SSRTTracerAvailable(),
				ssrt.loaded && ssrt.hiZBuiltFrame == globals::state->frameCount, Util::ConvertToDynamic(globals::state->screenSize).x,
				Util::ConvertToDynamic(globals::state->screenSize).y);
		}

		void LogOrderIfComplete(bool a_force)
		{
			if (g_loggedOrder)
				return;
			const bool complete = g_ordEndDeferred >= 0 && g_ordSAO >= 0 && g_ordSSR >= 0 && g_ordWaterMain >= 0;
			if (!complete && !a_force)
				return;
			g_loggedOrder = true;
			logger::info("[52f water SSR] draw order in frame {} (draw ordinals, -1 = not seen): EndDeferred {}, ISSAOComposite (fog) {}, water stencil {}, ISReflectionsRayTracing {}, main water surface {}",
				globals::state->frameCount, g_ordEndDeferred, g_ordSAO, g_ordWaterStencil, g_ordSSR, g_ordWaterMain);
		}

		void ReleaseISBindings(ID3D11DeviceContext* a_context)
		{
			if (!g_isBound)
				return;
			g_isBound = false;
			ID3D11ShaderResourceView* nullSrv = nullptr;
			// (52g) t98 and t99 (BindSSRTTracer binds both; 52f left the Hi-Z on t99), t103.
			ID3D11ShaderResourceView* nullSrvs[2] = { nullptr, nullptr };
			a_context->PSSetShaderResources(kSlotNormalRoughness, 2, nullSrvs);
			a_context->PSSetShaderResources(kSlotParams, 1, &nullSrv);
		}

		void ReleaseFogInputs(ID3D11DeviceContext* a_context)
		{
			if (!g_fogBound)
				return;
			g_fogBound = false;
			ID3D11ShaderResourceView* nullSrvs[kFogInputCount] = {};
			a_context->PSSetShaderResources(kSlotFogInputs, kFogInputCount, nullSrvs);
		}

		/// (52g) At the ISSAOComposite draw (its states applied): its PS b2 head (the game's fog constants for the deferred fog) copied on
		/// the GPU, so the water and the water SSR fog their reflections with exactly the values the on-screen sky gets.
		void CopyCompositeFog(ID3D11DeviceContext* a_context)
		{
			if (g_compositeFogFailed)
				return;
			if (!g_compositeFog) {
				D3D11_BUFFER_DESC desc{};
				desc.ByteWidth = kCompositeFogBytes;
				desc.Usage = D3D11_USAGE_DEFAULT;
				desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
				srv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
				srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
				srv.Buffer.FirstElement = 0;
				srv.Buffer.NumElements = kCompositeFogBytes / 16;
				auto device = globals::d3d::device;
				if (FAILED(device->CreateBuffer(&desc, nullptr, g_compositeFog.put())) ||
					FAILED(device->CreateShaderResourceView(g_compositeFog.get(), &srv, g_compositeFogSRV.put()))) {
					g_compositeFog = nullptr;
					g_compositeFogSRV = nullptr;
					g_compositeFogFailed = true;
					logger::warn("[52g water fog] could not create the fog constant copy; the water uses its own fog values");
					return;
				}
			}
			if (!g_context1Queried) {
				g_context1Queried = true;
				a_context->QueryInterface(IID_PPV_ARGS(g_context1.put()));
			}
			ID3D11Buffer* cb = nullptr;
			UINT firstConstant = 0, numConstants = 0;
			if (g_context1)
				g_context1->PSGetConstantBuffers1(2, 1, &cb, &firstConstant, &numConstants);
			else
				a_context->PSGetConstantBuffers(2, 1, &cb);
			if (!cb)
				return;
			D3D11_BUFFER_DESC desc{};
			cb->GetDesc(&desc);
			const UINT offset = firstConstant * 16;
			if (offset + kCompositeFogBytes <= desc.ByteWidth) {
				const D3D11_BOX box{ offset, 0, 0, offset + kCompositeFogBytes, 1, 1 };
				a_context->CopySubresourceRegion(g_compositeFog.get(), 0, 0, 0, 0, cb, 0, &box);
				g_compositeFogFrame = globals::state->frameCount;
			}
			cb->Release();
		}

		/// (52g) Binds t112-t114 for a water draw / the water SSR draw (only while Fog in Water Reflections is on).
		void BindFogInputs(ID3D11DeviceContext* a_context)
		{
			const auto& s = Batch39Engine::settings;
			if (!s.WaterReflFog)
				return;
			if (!g_fogParams) {
				try {
					g_fogParams = std::make_unique<StructuredBuffer>(StructuredBufferDesc<WaterReflectionFogParamsGPU>(1ull, false, true), 1);
					g_fogParams->CreateSRV();
				} catch (...) {
					g_fogParams.reset();
					logger::warn("[52g water fog] could not create the fog parameter buffer; reflections are fogged as sky");
					return;
				}
				g_fogParamsValid = false;
			}
			const uint32_t frame = globals::state->frameCount;
			auto& dc = globals::features::dynamicCubemaps;
			WaterReflectionFogParamsGPU params{};
			// The SSR draw comes before ISSAOComposite (last frame's copy), the water surfaces after it (this frame's).
			if (g_compositeFogSRV && g_compositeFogFrame != UINT32_MAX && frame - g_compositeFogFrame <= 2u)
				params.Flags |= 1u;
			ID3D11ShaderResourceView* positions = nullptr;
			if (dc.loaded && dc.reflectionsCaptureValid && dc.envCapturePositionReflectionsTexture && dc.envCapturePositionReflectionsTexture->srv) {
				positions = dc.envCapturePositionReflectionsTexture->srv.get();
				const auto eye = Util::GetEyePosition(0);
				params.CaptureOffset[0] = eye.x - dc.reflectionsCaptureEye.x;
				params.CaptureOffset[1] = eye.y - dc.reflectionsCaptureEye.y;
				params.CaptureOffset[2] = eye.z - dc.reflectionsCaptureEye.z;
				params.CaptureOffset[3] = 1.0f;
				params.Flags |= 2u;
			}
			if (s.WaterReflEngineSkyOnly)
				params.Flags |= 4u;
			if (!g_fogParamsValid || !(params == g_fogParamsUploaded)) {
				g_fogParams->Update(&params, sizeof(params));
				g_fogParamsUploaded = params;
				g_fogParamsValid = true;
			}
			if (g_fogBound)
				return;
			ID3D11ShaderResourceView* srvs[kFogInputCount] = { positions, (params.Flags & 1u) ? g_compositeFogSRV.get() : nullptr, g_fogParams->SRV() };
			a_context->PSSetShaderResources(kSlotFogInputs, kFogInputCount, srvs);
			g_fogBound = true;
		}

		void BindSSRTTracer(ID3D11DeviceContext* a_context)
		{
			auto& ssrt = globals::features::screenSpaceRayTracing;
			WaterSSRTParamsGPU params{};
			std::array<ID3D11ShaderResourceView*, 2> srvs{};
			if (SSRTTracerAvailable() && ssrt.texDepth && ssrt.hiZBuiltFrame == globals::state->frameCount) {
				params.Active = 1;
				params.MaxMips = std::min(ssrt.settings.MaxMips, ssrt.hiZTopMipBuilt);
				params.MaxSteps = kMaxSteps;
				params.Thickness = std::max(ssrt.settings.Thickness, 1.0f);
				srvs[0] = globals::game::renderer->GetRuntimeData().renderTargets[NORMALROUGHNESS].SRV;
				srvs[1] = ssrt.texDepth->srv.get();
			}
			if (!g_params) {
				try {
					g_params = std::make_unique<StructuredBuffer>(StructuredBufferDesc<WaterSSRTParamsGPU>(1ull, false, true), 1);
					g_params->CreateSRV();
				} catch (...) {
					g_params.reset();
					logger::warn("[52f water SSR] could not create the tracer's parameter buffer; the vanilla tracer runs");
					return;
				}
				g_paramsValid = false;
			}
			if (!g_paramsValid || !(params == g_paramsUploaded)) {
				g_params->Update(&params, sizeof(params));
				g_paramsUploaded = params;
				g_paramsValid = true;
			}
			a_context->PSSetShaderResources(kSlotNormalRoughness, 2, srvs.data());
			ID3D11ShaderResourceView* paramsSrv = g_params->SRV();
			a_context->PSSetShaderResources(kSlotParams, 1, &paramsSrv);
			g_isBound = true;
		}

		void CheckWaterBindings(ID3D11DeviceContext* a_context)
		{
			const uint32_t frame = globals::state->frameCount;
			if (g_blurCheckedFrame == frame)
				return;
			g_blurCheckedFrame = frame;
			std::array<ID3D11ShaderResourceView*, 2> srvs{};
			a_context->PSGetShaderResources(10, 2, srvs.data());
			g_blurValid = srvs[0] != nullptr;
			if (!g_loggedWaterBindings) {
				g_loggedWaterBindings = true;
				logger::info("[52f water SSR] main water pass (logged once): t10 SSRReflectionTex (blurred): {}", DescribeSRV(srvs[0]));
				logger::info("[52f water SSR] main water pass (logged once): t11 RawSSRReflectionTex: {}", DescribeSRV(srvs[1]));
			}
			for (auto* s : srvs)
				if (s)
					s->Release();
		}
	}

	bool SSRTTracerAvailable()
	{
		const auto& s = Batch39Engine::settings;
		const auto& dc = globals::features::dynamicCubemaps;
		const auto& ssrt = globals::features::screenSpaceRayTracing;
		return s.WaterReflTracer == static_cast<uint32_t>(Tracer::SSRT) && !REL::Module::IsVR() && dc.loaded && dc.settings.EnabledSSR && ssrt.loaded;
	}

	bool WantsHiZ()
	{
		return SSRTTracerAvailable();
	}

	uint32_t ShaderFlagBits()
	{
		using namespace Batch39Engine;
		const auto& s = settings;
		uint32_t flags = 0;
		if (s.WaterReflFog)
			flags |= ShaderFlag::WaterReflFog;
		if (SSRTTracerAvailable())
			flags |= ShaderFlag::WaterReflSSRT;
		if (s.WaterReflSkyHit)
			flags |= ShaderFlag::WaterReflSkyHit;
		flags |= (std::min(s.WaterReflAngleFade, 2u) << ShaderFlag::WaterReflFadeShift);
		if (s.WaterReflDebug)
			flags |= ShaderFlag::WaterReflDebug;
		if (g_blurValid)
			flags |= ShaderFlag::WaterReflBlurValid;
		return flags;
	}

	void OnDraw(RE::BSShader* a_shader, uint32_t a_pixelDescriptor)
	{
		auto context = globals::d3d::context;
		BeginFrameIfNeeded();
		++g_ordinal;
		if (!a_shader) {
			ReleaseISBindings(context);
			ReleaseFogInputs(context);
			return;
		}
		const auto type = a_shader->shaderType.get();
		if (type == RE::BSShader::Type::ImageSpace) {
			switch (Classify(a_shader)) {
			case ISKind::Reflections:
				if (g_ordSSR < 0)
					g_ordSSR = g_ordinal;
				BindSSRTTracer(context);
				ReleaseFogInputs(context);  // (52g) rebound with this frame's parameters
				BindFogInputs(context);
				if (!g_loggedBindings)
					LogReflectionsBindings(context);
				return;
			case ISKind::SAOComposite:
				if (g_ordSAO < 0)
					g_ordSAO = g_ordinal;
				CopyCompositeFog(context);  // (52g)
				break;
			default:
				break;
			}
		} else if (type == RE::BSShader::Type::Water) {
			ReleaseISBindings(context);
			BindFogInputs(context);  // (52g) every water draw (main, LOD, simple, the light passes; unused where the shader has no fog)
			const uint32_t technique = (a_pixelDescriptor >> 11) & 0xF;
			constexpr uint32_t kStencil = static_cast<uint32_t>(SIE::ShaderCache::WaterShaderTechniques::Stencil);
			if (technique == kStencil) {
				if (g_ordWaterStencil < 0)
					g_ordWaterStencil = g_ordinal;
			} else if (technique == 0) {
				// The main water surface pass: the one that samples the SSR textures (t10 blurred, t11 raw).
				if (g_ordWaterMain < 0)
					g_ordWaterMain = g_ordinal;
				CheckWaterBindings(context);
				if (!g_loggedOrder) {
					++g_orderFramesSeen;
					LogOrderIfComplete(g_orderFramesSeen > 600);
				}
			}
			return;
		}
		ReleaseISBindings(context);
		ReleaseFogInputs(context);
	}

	void NoteEndDeferred()
	{
		BeginFrameIfNeeded();
		if (g_ordEndDeferred < 0)
			g_ordEndDeferred = g_ordinal;
	}

	void DrawSettings()
	{
		auto& s = Batch39Engine::settings;
		if (ImGui::TreeNodeEx("Water Reflections", ImGuiTreeNodeFlags_DefaultOpen)) {
			ImGui::Checkbox("Fog in Water Reflections", &s.WaterReflFog);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(
					"On (default): everything the water reflects gets the fog it has on screen. Reflected sky = the fogged sky you see\n"
					"(also where the reflection comes from the screen); reflected banks, trees and buildings = as foggy as they look on\n"
					"screen at their distance, so near ones stay clear on a clear day and turn grey in fog. No change indoors or while\n"
					"Exponential Height Fog is off. Off: as in 52e (unfogged reflections).");
			ImGui::Indent();
			ImGui::BeginDisabled(!s.WaterReflFog);
			ImGui::Checkbox("Engine Cubemap: Fog Only Its Sky", &s.WaterReflEngineSkyOnly);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(
					"Water farther than about 15 m reflects mostly the game's small cubemap (distant land and sky), unless \"Hand off to\n"
					"Dynamic Cubemaps\" is on. Its distant land was already fogged when the game drew it.\n"
					"On (default): only its sky gets the fog (where Dynamic Cubemaps sees sky in that direction).\n"
					"Off: all of it is fogged like sky (as 52f did), for comparison.");
			ImGui::EndDisabled();
			ImGui::Unindent();

			static constexpr const char* kTracers[] = { "Vanilla", "SSRT" };
			int tracer = static_cast<int>(std::min(s.WaterReflTracer, 1u));
			ImGui::SetNextItemWidth(180.0f);
			if (ImGui::Combo("Tracer", &tracer, kTracers, IM_ARRAYSIZE(kTracers)))
				s.WaterReflTracer = static_cast<uint32_t>(tracer);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(
					"How the water's screen-space reflection looks for what to reflect.\n"
					"SSRT (default): Screen Space Ray Tracing's ray march (the one its reflections use), one exact mirror ray per\n"
					"pixel. Banks, trees and buildings on screen show up in the water (with their on-screen fog while Fog in Water Reflections is on), also when\n"
					"looking down near the shore, with only a thin fade at the screen edges.\n"
					"Vanilla: the game's own tracer, exactly as in 52e.");
			if (s.WaterReflTracer == static_cast<uint32_t>(Tracer::SSRT) && !SSRTTracerAvailable()) {
				if (!globals::features::dynamicCubemaps.loaded || !globals::features::dynamicCubemaps.settings.EnabledSSR)
					ImGui::TextDisabled("(needs Dynamic Cubemaps > Enable Screen Space Reflections; the water has no SSR now)");
				else
					ImGui::TextDisabled("(needs Screen Space Ray Tracing; the Vanilla tracer runs)");
			}

			ImGui::BeginDisabled(s.WaterReflTracer != static_cast<uint32_t>(Tracer::SSRT));
			ImGui::Checkbox("Sky Counts as a Hit", &s.WaterReflSkyHit);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(
					"SSRT tracer only. On (default): a reflected ray that reaches the sky on screen takes that sky's colour (with its\n"
					"fog while Fog in Water Reflections is on) instead of the cubemap's. Off: such rays fall back to the cubemap.");
			ImGui::EndDisabled();

			static constexpr const char* kFades[] = { "Vanilla 45 deg", "Upstream", "Fresnel Only" };
			int fade = static_cast<int>(std::min(s.WaterReflAngleFade, 2u));
			ImGui::SetNextItemWidth(180.0f);
			if (ImGui::Combo("Angle Fade", &fade, kFades, IM_ARRAYSIZE(kFades)))
				s.WaterReflAngleFade = static_cast<uint32_t>(fade);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(
					"How much of the screen-space reflection is kept when looking down at the water.\n"
					"Vanilla 45 deg: the game's curve (half at 30 degrees down, none from 45 degrees down; as in 52e).\n"
					"Upstream (default): the upstream Community Shaders curve (87% at 30 degrees, 71% at 45, none straight down).\n"
					"Fresnel Only: no extra fade; the water's own Fresnel reflectance already makes reflections faint looking down.");
			ImGui::TreePop();
		}

		if (ImGui::TreeNodeEx("Diagnostics", ImGuiTreeNodeFlags_None)) {
			ImGui::Checkbox("Debug View: Water Reflection Source", &s.WaterReflDebug);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(
					"Colours the water by where its reflection comes from:\n"
					"green = something on screen (screen hit), cyan = the sky on screen (Sky Counts as a Hit),\n"
					"blue = the cubemap (no screen-space reflection there), grey = the Angle Fade gives the screen\n"
					"reflection no weight here. Mixed colours: a blend by the reflection's confidence.\n"
					"(Orange is reserved for ray-traced reflections, if they come back.) Not saved.");
			if (s.WaterReflDebug)
				ImGui::TextDisabled("green = screen hit, cyan = sky hit, blue = cubemap, grey = angle fade 0");
			ImGui::TreePop();
		}
	}
}
