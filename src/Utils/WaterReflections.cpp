// (52f) Water reflections: fogged cubemap fallback (E) and the SSRT tracer in the engine's water SSR slot (A).
// (52g) The fog redone: every reflected colour gets the fog it has on screen (Common/WaterReflectionFog.hlsli).
// See WaterReflections.h, specs/spec-batch52f.md and specs/spec-batch52g.md.
#include "Utils/WaterReflections.h"
#include "Features/Upscaling/WorldCamera.h"  // (54o) the one world-camera read

#include <array>
#include <d3d11_1.h>
#include <format>
#include <imgui.h>
#include <string>
#include <vector>

#include "Buffer.h"
#include "Deferred.h"
#include "Features/DynamicCubemaps.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/RayTracing.h"
#include "Features/ScreenSpaceRayTracing.h"
#include "Features/WaterEffects.h"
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

		// (53e) Water Reflection Chain (Common/WaterReflectionCapture.hlsli, Common/WaterReflectionChain.hlsli): t115 the capture's
		// positions, t116 its raw colours (6-slice Texture2DArray views of Dynamic Cubemaps' capture), t117 WaterChainParamsGPU; water
		// draws and the water SSR draw, only while the chain is on. u1 (water SSR draw only) the pixel-share counter, Diagnostics only.
		constexpr uint32_t kSlotChainInputs = 115;
		constexpr uint32_t kChainInputCount = 3;
		constexpr uint32_t kCounterUAVSlot = 1;
		constexpr float kParallaxRatio = 10.0f;  // the DC texel is used when its content is >= 10 x the water distance away (< ~6 deg error)
		constexpr uint32_t kCounterLayers = 14;  // (53j) 8 -> 13: + the ray-traced layer's own answer (WaterReflectionChain::kLayerRT*); (53p) + remembered
		constexpr uint32_t kCounterBuckets = 32;
		constexpr uint32_t kCounterBytes = kCounterLayers * kCounterBuckets * 4;
		constexpr uint32_t kCounterRing = 3;
		constexpr double kCounterScale = 1024.0;
		namespace ChainFlag  // mirrors WaterCapture::kFlag*
		{
			constexpr uint32_t Chain = 1u;
			constexpr uint32_t March = 2u;
			constexpr uint32_t Parallax = 4u;
			constexpr uint32_t CaptureValid = 8u;
			constexpr uint32_t Counter = 16u;
			constexpr uint32_t DynamicCubemaps = 32u;
			constexpr uint32_t RT = 64u;  // (53f) layer (1): t118 / t119 bound for the water SSR draw
			constexpr uint32_t MarchClean = 128u;  // (53h) WaterReflectionChain::kFlagMarchClean: "Cubemap March: Clean Edges"
			constexpr uint32_t DistantCapture = 256u;  // (53j) WaterCapture::kFlagDistantCapture: "Off-screen Distant Reflections: Use Capture"
			constexpr uint32_t RTClean = 512u;  // (53p) WaterCapture::kFlagRTClean: layer (1) runs the clean path (WaterRT::kRTClean) this frame
		}
		// (53f) Layer (1), the ray-traced hit (Common/WaterReflectionRT.hlsli): t118 the hit record, t119 the material colours; water SSR draw
		// only, this frame's (RayTracing::AcquireWaterReflections), released on the next draw.
		constexpr uint32_t kSlotRTInputs = 118;
		RayTracing::WaterReflectionRT g_rt{};
		uint32_t g_rtFrame = UINT32_MAX;
		bool g_rtBound = false;

		// Mirrors WaterCapture::ParamsData (Common/WaterReflectionCapture.hlsli, t117).
		struct WaterChainParamsGPU
		{
			float CaptureOffset[4] = { 0.0f, 0.0f, 0.0f, 0.0f };  // camera eye now - the bound capture's eye
			uint32_t Flags = 0;
			float ParallaxRatio = 0.0f;
			uint32_t CubeSize = 0;
			uint32_t Pad0 = 0;
			uint32_t Reserved[4] = { 0, 0, 0, 0 };  // (53f) the ray-traced layer
			bool operator==(const WaterChainParamsGPU&) const = default;
		};
		static_assert(sizeof(WaterChainParamsGPU) == 48);

		std::unique_ptr<StructuredBuffer> g_chainParams;
		WaterChainParamsGPU g_chainParamsUploaded{};
		bool g_chainParamsValid = false;
		bool g_chainBound = false;
		bool g_chainParamsFailed = false;

		struct CaptureView
		{
			const ID3D11Texture2D* resource = nullptr;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
		};
		CaptureView g_viewPosReflections, g_viewRawReflections, g_viewPosPlain, g_viewRawPlain;
		bool g_viewWarned = false;

		// Pixel-share counter.
		winrt::com_ptr<ID3D11Buffer> g_counter;
		winrt::com_ptr<ID3D11UnorderedAccessView> g_counterUAV;
		std::array<winrt::com_ptr<ID3D11Buffer>, kCounterRing> g_counterStaging{};
		std::array<uint32_t, kCounterRing> g_counterStagingFrame{ UINT32_MAX, UINT32_MAX, UINT32_MAX };
		uint32_t g_counterNext = 0;
		bool g_counterBound = false;
		bool g_counterFailed = false;
		uint32_t g_counterBoundFrame = UINT32_MAX;     // (53p) the last frame the counter was bound for the water SSR draw
		uint32_t g_counterDisplacedFrame = UINT32_MAX; // (53p) ... and found displaced from u1 after it (its copy skipped)
		bool g_counterDisplacedLogged = false;
		uint32_t g_rtDebugMode = 0;  // (53p) Water Reflection Source sub-view: 0 source, 1 RT hit type, 2 RT hit distance (not saved)
		bool g_ownerForced = false;  // (53p) Ray Tracing's Reflection Owner view is shown (SetOwnerView; not saved)
		/// (53p) The source view is on (its own switch, or forced by Reflection Owner) and its sub-mode (3 = owner palette).
		bool DebugViewOn() { return Batch39Engine::settings.WaterReflDebug || g_ownerForced; }
		uint32_t DebugSubMode() { return g_ownerForced ? 3u : std::min(g_rtDebugMode, 3u); }
		std::array<double, kCounterLayers> g_counterTotals{};
		uint32_t g_counterResultFrame = UINT32_MAX;

		// What the last water SSR draw ran with (the status line).
		uint32_t g_ssrFrame = UINT32_MAX;
		bool g_ssrSSRTActive = false;
		uint32_t g_ssrChainFlags = 0;
		bool g_ssrInteriorCapture = false;

		// (53e) One-time census of the raw water descriptors (the cache strips Reflections / Cubemap / Interior from its key).
		struct WaterCensus
		{
			uint64_t draws = 0, cubemap = 0, planar = 0, noReflections = 0, interior = 0, lod = 0;
			uint32_t firstPlanar = 0, firstNoReflections = 0;
			uint32_t framesWithWater = 0;
			uint32_t lastFrame = UINT32_MAX;
			bool logged = false;
		};
		WaterCensus g_census;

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
				const auto eye = UpscalingCamera::GetWorldCamera().eyePosition;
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

		// ---- (53e) Water Reflection Chain ---------------------------------------------------------------------------------------

		/// A 6-slice Texture2DArray view (mip 0) of a Dynamic Cubemaps capture texture: the shaders Load exact texels (no sampler).
		ID3D11ShaderResourceView* CaptureArrayView(CaptureView& a_view, Texture2D* a_texture)
		{
			if (!a_texture || !a_texture->resource)
				return nullptr;
			if (a_view.resource == a_texture->resource.get() && a_view.srv)
				return a_view.srv.get();
			a_view.srv = nullptr;
			a_view.resource = a_texture->resource.get();
			D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
			desc.Format = a_texture->desc.Format;
			if (a_texture->srv) {
				D3D11_SHADER_RESOURCE_VIEW_DESC cube{};
				a_texture->srv->GetDesc(&cube);
				desc.Format = cube.Format;
			}
			desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
			desc.Texture2DArray.MostDetailedMip = 0;
			desc.Texture2DArray.MipLevels = 1;
			desc.Texture2DArray.FirstArraySlice = 0;
			desc.Texture2DArray.ArraySize = a_texture->desc.ArraySize;
			if (FAILED(globals::d3d::device->CreateShaderResourceView(a_texture->resource.get(), &desc, a_view.srv.put()))) {
				a_view.srv = nullptr;
				if (!g_viewWarned) {
					g_viewWarned = true;
					logger::warn("[53e water chain] could not view the Dynamic Cubemaps capture as a texture array; no cubemap march / parallax choice");
				}
				return nullptr;
			}
			return a_view.srv.get();
		}

		bool CounterWanted()
		{
			return ChainActive() && DebugViewOn() && !g_counterFailed;
		}

		bool EnsureCounter()
		{
			if (g_counter)
				return true;
			if (g_counterFailed)
				return false;
			auto device = globals::d3d::device;
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = kCounterBytes;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
			D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
			uav.Format = DXGI_FORMAT_R32_TYPELESS;
			uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			uav.Buffer.FirstElement = 0;
			uav.Buffer.NumElements = kCounterBytes / 4;
			uav.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
			bool ok = SUCCEEDED(device->CreateBuffer(&desc, nullptr, g_counter.put())) &&
			          SUCCEEDED(device->CreateUnorderedAccessView(g_counter.get(), &uav, g_counterUAV.put()));
			D3D11_BUFFER_DESC staging{};
			staging.ByteWidth = kCounterBytes;
			staging.Usage = D3D11_USAGE_STAGING;
			staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			for (auto& s : g_counterStaging)
				ok = ok && SUCCEEDED(device->CreateBuffer(&staging, nullptr, s.put()));
			if (!ok) {
				g_counter = nullptr;
				g_counterUAV = nullptr;
				for (auto& s : g_counterStaging)
					s = nullptr;
				g_counterFailed = true;
				logger::warn("[53e water chain] could not create the pixel-share counter; the readout stays empty");
				return false;
			}
			return true;
		}

		/// After the water SSR draw (at the next draw): unbinds the counter if it is still bound and copies it for the readback.
		void ReleaseCounter(ID3D11DeviceContext* a_context)
		{
			if (!g_counterBound)
				return;
			g_counterBound = false;
			ID3D11UnorderedAccessView* current = nullptr;
			a_context->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, kCounterUAVSlot, 1, &current);
			const bool stillBound = current == g_counterUAV.get();
			if (current) {
				// Still at u1 (an engine render target at slot 1 would have displaced it): unbind it, the render targets stay.
				if (stillBound) {
					ID3D11UnorderedAccessView* nullUav = nullptr;
					a_context->OMSetRenderTargetsAndUnorderedAccessViews(D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL, nullptr, nullptr, kCounterUAVSlot, 1, &nullUav, nullptr);
				}
				current->Release();
			}
			// (53p) Displaced before the draw ended (the engine set its render targets after the bind, or another view took u1): what the counter
			// holds is not this draw's count (zeros). Logged once; no copy (the readout says so instead of "no water SSR pass seen").
			if (!stillBound) {
				g_counterDisplacedFrame = globals::state->frameCount;
				if (!g_counterDisplacedLogged) {
					g_counterDisplacedLogged = true;
					logger::warn("[53p water chain] the pixel-share counter was no longer bound at u{} after the water SSR draw ({}); the readout cannot count",
						kCounterUAVSlot, current ? "another view took the slot" : "the slot was cleared, e.g. by the engine setting its render targets");
				}
				return;
			}
			const uint32_t slot = g_counterNext;
			g_counterNext = (g_counterNext + 1) % kCounterRing;
			a_context->CopyResource(g_counterStaging[slot].get(), g_counter.get());
			g_counterStagingFrame[slot] = globals::state->frameCount;
		}

		/// Reads back finished copies (2+ frames old) without waiting.
		void PollCounter(ID3D11DeviceContext* a_context)
		{
			if (!g_counter)
				return;
			const uint32_t frame = globals::state->frameCount;
			for (uint32_t i = 0; i < kCounterRing; ++i) {
				const uint32_t slot = (g_counterNext + i) % kCounterRing;  // oldest first
				if (g_counterStagingFrame[slot] == UINT32_MAX || frame - g_counterStagingFrame[slot] < 2u)
					continue;
				D3D11_MAPPED_SUBRESOURCE mapped{};
				if (a_context->Map(g_counterStaging[slot].get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped) != S_OK)
					continue;
				const auto* values = static_cast<const uint32_t*>(mapped.pData);
				std::array<double, kCounterLayers> totals{};
				for (uint32_t layer = 0; layer < kCounterLayers; ++layer)
					for (uint32_t b = 0; b < kCounterBuckets; ++b)
						totals[layer] += static_cast<double>(values[layer * kCounterBuckets + b]) / kCounterScale;
				a_context->Unmap(g_counterStaging[slot].get(), 0);
				g_counterTotals = totals;
				g_counterResultFrame = g_counterStagingFrame[slot];
				g_counterStagingFrame[slot] = UINT32_MAX;
			}
		}

		void BindCounter(ID3D11DeviceContext* a_context)
		{
			UINT zeros[4] = { 0, 0, 0, 0 };
			a_context->ClearUnorderedAccessViewUint(g_counterUAV.get(), zeros);
			ID3D11UnorderedAccessView* uav = g_counterUAV.get();
			a_context->OMSetRenderTargetsAndUnorderedAccessViews(D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL, nullptr, nullptr, kCounterUAVSlot, 1, &uav, nullptr);
			g_counterBound = true;
			g_counterBoundFrame = globals::state->frameCount;  // (53p)
		}

		void ReleaseRTInputs(ID3D11DeviceContext* a_context)
		{
			if (!g_rtBound)
				return;
			g_rtBound = false;
			ID3D11ShaderResourceView* nullSrvs[2] = {};
			a_context->PSSetShaderResources(kSlotRTInputs, 2, nullSrvs);
		}

		void ReleaseChainInputs(ID3D11DeviceContext* a_context)
		{
			ReleaseRTInputs(a_context);  // (53f)
			if (!g_chainBound)
				return;
			g_chainBound = false;
			ID3D11ShaderResourceView* nullSrvs[kChainInputCount] = {};
			a_context->PSSetShaderResources(kSlotChainInputs, kChainInputCount, nullSrvs);
		}

		/// Binds t115-t117 (water draws, the water SSR draw) while the chain is on. Returns the flags uploaded (0 = not bound).
		uint32_t BindChainInputs(ID3D11DeviceContext* a_context, bool a_counter)
		{
			if (!ChainActive() || g_chainParamsFailed)
				return 0;
			const auto& s = Batch39Engine::settings;
			if (!g_chainParams) {
				try {
					g_chainParams = std::make_unique<StructuredBuffer>(StructuredBufferDesc<WaterChainParamsGPU>(1ull, false, true), 1);
					g_chainParams->CreateSRV();
				} catch (...) {
					g_chainParams.reset();
					g_chainParamsFailed = true;
					logger::warn("[53e water chain] could not create the chain's parameter buffer; water reflections as in 53d");
					return 0;
				}
				g_chainParamsValid = false;
			}
			auto& dc = globals::features::dynamicCubemaps;
			WaterChainParamsGPU params{};
			params.Flags = ChainFlag::Chain;
			params.ParallaxRatio = kParallaxRatio;
			if (s.WaterReflChainParallax)
				params.Flags |= ChainFlag::Parallax;
			if (s.WaterReflChainDistantCapture)
				params.Flags |= ChainFlag::DistantCapture;  // (53j)
			if (a_counter)
				params.Flags |= ChainFlag::Counter;
			ID3D11ShaderResourceView* srvs[kChainInputCount] = {};
			bool interiorCapture = false;
			if (dc.loaded) {
				params.Flags |= ChainFlag::DynamicCubemaps;
				// Indoors only the plain capture updates (the "with sky" one is stale there): use it and its eye.
				interiorCapture = Util::IsInterior();
				Texture2D* positions = interiorCapture ? dc.envCapturePositionTexture.get() : dc.envCapturePositionReflectionsTexture.get();
				Texture2D* raw = interiorCapture ? dc.envCaptureRawTexture.get() : dc.envCaptureRawReflectionsTexture.get();
				const bool valid = interiorCapture ? dc.plainCaptureValid : dc.reflectionsCaptureValid;
				const auto& captureEye = interiorCapture ? dc.plainCaptureEye : dc.reflectionsCaptureEye;
				if (valid) {
					srvs[0] = CaptureArrayView(interiorCapture ? g_viewPosPlain : g_viewPosReflections, positions);
					srvs[1] = CaptureArrayView(interiorCapture ? g_viewRawPlain : g_viewRawReflections, raw);
				}
				if (srvs[0] && srvs[1]) {
					const auto eye = UpscalingCamera::GetWorldCamera().eyePosition;
					params.CaptureOffset[0] = eye.x - captureEye.x;
					params.CaptureOffset[1] = eye.y - captureEye.y;
					params.CaptureOffset[2] = eye.z - captureEye.z;
					params.CaptureOffset[3] = 1.0f;
					params.CubeSize = positions->desc.Width;
					params.Flags |= ChainFlag::CaptureValid;
					if (s.WaterReflChainMarch)
						params.Flags |= ChainFlag::March;
					if (s.WaterReflChainMarch && s.WaterReflChainMarchClean)
						params.Flags |= ChainFlag::MarchClean;  // (53h)
				} else {
					srvs[0] = srvs[1] = nullptr;
				}
			}
			g_ssrInteriorCapture = interiorCapture;
			// (53f) Layer (1) this frame (the water SSR draw acquired it; the water draws keep the same parameters: they do not read them).
			const bool rt = g_rtFrame == globals::state->frameCount && g_rt.record;
			// (53p) The debug sub-mode (bits 12-13) goes out with or without layer (1): Reflection Owner (3) colours the water in Off / Water Only too.
			params.Reserved[1] = DebugViewOn() ? (DebugSubMode() << 12) : 0u;
			if (rt) {
				params.Flags |= ChainFlag::RT;
				params.Reserved[0] = g_rt.packedSize;
				// (53p) + the debug sub-view (WaterRT::kDebugShift: hit type / distance, only with the source view on and the clean path)
				params.Reserved[1] = g_rt.flags | (DebugViewOn() ? (DebugSubMode() << 12) : 0u);
				if (g_rt.flags & 32u)
					params.Flags |= ChainFlag::RTClean;
				std::memcpy(&params.Reserved[2], &g_rt.brightness, sizeof(float));
			}
			if (!g_chainParamsValid || !(params == g_chainParamsUploaded)) {
				g_chainParams->Update(&params, sizeof(params));
				g_chainParamsUploaded = params;
				g_chainParamsValid = true;
			}
			if (!g_chainBound) {
				srvs[2] = g_chainParams->SRV();
				a_context->PSSetShaderResources(kSlotChainInputs, kChainInputCount, srvs);
				g_chainBound = true;
			}
			return params.Flags;
		}

		void NoteWaterCensus(uint32_t a_pixelDescriptor)
		{
			if (g_census.logged)
				return;
			using F = SIE::ShaderCache::WaterShaderFlags;
			const uint32_t technique = (a_pixelDescriptor >> 11) & 0xF;
			if (technique == static_cast<uint32_t>(SIE::ShaderCache::WaterShaderTechniques::Stencil))
				return;
			const uint32_t frame = globals::state->frameCount;
			if (frame != g_census.lastFrame) {
				g_census.lastFrame = frame;
				++g_census.framesWithWater;
			}
			++g_census.draws;
			const bool reflections = (a_pixelDescriptor & static_cast<uint32_t>(F::Reflections)) != 0;
			const bool cubemap = (a_pixelDescriptor & static_cast<uint32_t>(F::Cubemap)) != 0;
			if (a_pixelDescriptor & static_cast<uint32_t>(F::Interior))
				++g_census.interior;
			if (technique == static_cast<uint32_t>(SIE::ShaderCache::WaterShaderTechniques::Lod))
				++g_census.lod;
			if (!reflections) {
				if (!g_census.noReflections)
					g_census.firstNoReflections = a_pixelDescriptor;
				++g_census.noReflections;
			} else if (!cubemap) {
				if (!g_census.planar)
					g_census.firstPlanar = a_pixelDescriptor;
				++g_census.planar;
			} else {
				++g_census.cubemap;
			}
			if (g_census.framesWithWater >= 600) {
				g_census.logged = true;
				logger::info("[53e water census] raw water descriptors over {} frames with water ({} draws, stencil draws not counted): cubemap {}, planar ReflectionTex branch (Reflections without Cubemap) {}{}, no Reflections flag (flat colour) {}{}; interior {}, LOD {} (logged once)",
					g_census.framesWithWater, g_census.draws, g_census.cubemap, g_census.planar,
					g_census.planar ? std::format(" (first 0x{:08X})", g_census.firstPlanar) : std::string(), g_census.noReflections,
					g_census.noReflections ? std::format(" (first 0x{:08X})", g_census.firstNoReflections) : std::string(), g_census.interior, g_census.lod);
			}
		}

		void DrawChainStatus()
		{
			const auto& s = Batch39Engine::settings;
			if (!s.WaterReflChain) {
				ImGui::TextDisabled("Now: chain off - water reflections exactly as in 53d.");
				return;
			}
			if (REL::Module::IsVR()) {
				ImGui::TextDisabled("Now: the chain does not run in VR - water reflections as in 53d.");
				return;
			}
			auto& dc = globals::features::dynamicCubemaps;
			auto& ehf = globals::features::exponentialHeightFog;
			const uint32_t frame = globals::state->frameCount;
			const bool interior = Util::IsInterior();
			std::vector<std::string> notes;
			std::string chain;
			const bool ssrSeen = g_ssrFrame != UINT32_MAX && frame - g_ssrFrame <= 60u;
			if (!dc.loaded) {
				notes.push_back("Screen tracer + cubemap march: off, need Dynamic Cubemaps (F11 > Advanced > Disable at Boot: Dynamic Cubemaps is ticked)");
			} else if (!dc.settings.EnabledSSR) {
				notes.push_back("Screen tracer + cubemap march: off, need F11 > Materials > Dynamic Cubemaps > Enable Screen Space Reflections");
			} else if (!ssrSeen) {
				notes.push_back("Screen tracer + cubemap march: the game ran no water SSR pass in the last second (no reflecting water in view, or SkyrimPrefs.ini bScreenSpaceReflectionEnabled=0)");
			} else {
				const bool ssrtSelected = s.WaterReflTracer == static_cast<uint32_t>(Tracer::SSRT);
				const bool ssrtRuns = ssrtSelected && g_ssrSSRTActive;
				chain = ssrtRuns ? "Screen tracer (SSRT)" : "Screen tracer (Vanilla)";
				if (ssrtSelected && !SSRTTracerAvailable())
					notes.push_back("SSRT tracer: Screen Space Ray Tracing not loaded (F11 > Advanced > Disable at Boot), using the vanilla tracer");
				else if (ssrtSelected && !g_ssrSSRTActive)
					notes.push_back("SSRT tracer: Hi-Z not built this frame, using the vanilla tracer");
				if (!s.WaterReflChainMarch)
					notes.push_back("Cubemap march: off (Cubemap March checkbox below)");
				else if (!(g_ssrChainFlags & ChainFlag::CaptureValid))
					notes.push_back("Cubemap march: no Dynamic Cubemaps capture yet (right after loading)");
				else
					chain += std::string(g_ssrInteriorCapture ? " -> Cubemap march (plain capture, interior, " : " -> Cubemap march (") + (s.WaterReflChainMarchClean ? "clean edges)" : "53g edges)");  // (53h)
			}
			// (53f) Layer (1), the ray-traced hit: first by default, after the screen tracer with "Screen First".
			{
				auto& rt = globals::features::rayTracing;
				const std::string rtState = rt.WaterReflectionsState();
				if (rtState.empty() && !chain.empty()) {
					if (rt.settings.ReflectionsScreenFirst) {
						const auto cut = chain.find(" -> ");
						chain.insert(cut == std::string::npos ? chain.size() : cut, " -> Ray-traced hits");
					} else {
						chain = "Ray-traced hits -> " + chain;
					}
				} else {
					notes.push_back("RT: " + (rtState.empty() ? std::string("off - the screen tracer has no water SSR pass to run in") : rtState));
				}
			}
			std::string cube;
			if (!dc.loaded) {
				cube = "Engine cubemap";
			} else if (Batch39Engine::ReflHandOffActive()) {
				cube = "Dynamic Cubemaps";
				notes.push_back("Cubemap: Dynamic Cubemaps at every distance, because F11 > Water > Water Effects > Reflection Cubemap > Hand off to Dynamic Cubemaps is on");
			} else if (!s.WaterReflChainParallax) {
				cube = "Cubemap (by distance)";
				notes.push_back("Cubemap: by water distance as in 53d (Choose Cubemap by Parallax off)");
			} else if (interior) {
				cube = "Dynamic Cubemaps (interior: no engine cubemap)";
			} else if (!(g_ssrChainFlags & ChainFlag::CaptureValid) && ssrSeen) {
				cube = "Cubemap (by distance until the first capture)";
			} else {
				cube = "Cubemap (by parallax)";
			}
			chain += chain.empty() ? cube : " -> " + cube;
			if (!s.WaterReflFog)
				notes.push_back("Fog: off (Fog in Water Reflections below)");
			else if (!ehf.loaded || !ehf.settings.enabled)
				notes.push_back("Fog: Exponential Height Fog off (F11 > Lighting > Exponential Height Fog > Enable Exponential Height Fog)");
			else if (interior)
				notes.push_back("Fog: none indoors (as on screen)");
			else
				chain += " (fogged as on screen)";
			auto state = globals::state;
			if (!state->ShaderEnabled(RE::BSShader::Type::Water) || !state->ShaderEnabled(RE::BSShader::Type::ImageSpace))
				notes.push_back("Everything above: off, needs F11 > Advanced > Developer > Replace Original Shaders: Water and ImageSpace");
			static constexpr const char* kFadeNames[] = { "Vanilla 45 deg", "Upstream", "Fresnel Only" };
			notes.push_back(std::format("Angle Fade: Fresnel Only while the chain is on (your value \"{}\" is kept)", kFadeNames[std::min(s.WaterReflAngleFade, 2u)]));

			ImGui::PushTextWrapPos(0.0f);
			ImGui::TextUnformatted(("Now: " + chain).c_str());
			for (const auto& n : notes)
				ImGui::TextDisabled("  %s", n.c_str());
			ImGui::PopTextWrapPos();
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

	bool ChainActive()
	{
		return Batch39Engine::settings.WaterReflChain && !REL::Module::IsVR();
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
		// (53e) While the Water Reflection Chain is on, Angle Fade = Fresnel Only (the chain's layers carry their own confidence); the
		// saved value is kept and applies again when the chain is off.
		const uint32_t fade = ChainActive() ? static_cast<uint32_t>(AngleFade::FresnelOnly) : std::min(s.WaterReflAngleFade, 2u);
		flags |= (fade << ShaderFlag::WaterReflFadeShift);
		if (DebugViewOn())  // (53p) + Reflection Owner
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
		ReleaseCounter(context);  // (53e) after the water SSR draw: unbind + copy for the readback
		if (!a_shader) {
			ReleaseISBindings(context);
			ReleaseFogInputs(context);
			ReleaseChainInputs(context);
			return;
		}
		const auto type = a_shader->shaderType.get();
		if (type == RE::BSShader::Type::ImageSpace) {
			switch (Classify(a_shader)) {
			case ISKind::Reflections:
				{
					if (g_ordSSR < 0)
						g_ordSSR = g_ordinal;
					BindSSRTTracer(context);
					ReleaseFogInputs(context);  // (52g) rebound with this frame's parameters
					BindFogInputs(context);
					// (53e) Water Reflection Chain: t115-t117 (+ the pixel-share counter at u1 while the debug view is on).
					ReleaseChainInputs(context);
					PollCounter(context);
					// (53f) Layer (1): this frame's water rays (the SSR image's width also sets which pixels the next frame traces).
					if (ChainActive() && globals::features::rayTracing.loaded) {
						D3D11_VIEWPORT vp{};
						UINT vpCount = 1;
						context->RSGetViewports(&vpCount, &vp);
						RayTracing::WaterReflectionRT rt{};
						// (53o) The draw's ColorTex (t1): the screen side of the water records' brightness comparison / RT Shading vs Screen.
						winrt::com_ptr<ID3D11ShaderResourceView> colorTex;
						context->PSGetShaderResources(1, 1, colorTex.put());
						if (globals::features::rayTracing.AcquireWaterReflections(context, vpCount ? static_cast<uint32_t>(vp.Width + 0.5f) : 0u, rt, colorTex.get())) {
							g_rt = rt;
							g_rtFrame = globals::state->frameCount;
						}
					}
					const bool counter = CounterWanted() && EnsureCounter();
					g_ssrChainFlags = BindChainInputs(context, counter);
					if ((g_ssrChainFlags & ChainFlag::RT) && !g_rtBound) {
						ID3D11ShaderResourceView* rtSrvs[2] = { g_rt.record, g_rt.shade };
						context->PSSetShaderResources(kSlotRTInputs, 2, rtSrvs);
						g_rtBound = true;
					}
					if (counter && g_ssrChainFlags)
						BindCounter(context);
					g_ssrFrame = globals::state->frameCount;
					g_ssrSSRTActive = g_paramsValid && g_paramsUploaded.Active != 0;
					if (!g_loggedBindings)
						LogReflectionsBindings(context);
					return;
				}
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
			BindChainInputs(context, CounterWanted() && g_counter);  // (53e) Choose Cubemap by Parallax, the debug view's cube colours
			NoteWaterCensus(a_pixelDescriptor);                       // (53e) one-time log
			WaterEffects::NoteWaterDraw(a_pixelDescriptor);           // (W1) Water Body / Ripples and Flow "running" lines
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
		ReleaseChainInputs(context);
	}

	void NoteEndDeferred()
	{
		BeginFrameIfNeeded();
		if (g_ordEndDeferred < 0)
			g_ordEndDeferred = g_ordinal;
	}

	void SetOwnerView(bool a_on)
	{
		g_ownerForced = a_on;
	}

	void DrawSettings()
	{
		auto& s = Batch39Engine::settings;
		if (ImGui::TreeNodeEx("Water Reflections", ImGuiTreeNodeFlags_DefaultOpen)) {
			// (53e) What the water's reflection is made of right now, and what each missing layer depends on.
			DrawChainStatus();

			ImGui::Checkbox("Water Reflection Chain", &s.WaterReflChain);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(
					"On (default): the water's reflection is one chain. Each step only fills what the step before could not:\n"
					"1. the screen tracer (what is on screen),\n"
					"2. the cubemap march (objects off screen, e.g. banks and treetops above the screen edge, found along the\n"
					"   reflected ray in Dynamic Cubemaps' capture),\n"
					"3. a cubemap, chosen by how misplaced its content would look on this water (parallax).\n"
					"The line above shows which steps run now and what a missing one needs. Angle Fade is set aside meanwhile.\n"
					"Off: exactly as in 53d.");
			ImGui::Indent();
			ImGui::BeginDisabled(!s.WaterReflChain);
			ImGui::Checkbox("Cubemap March (off-screen objects)", &s.WaterReflChainMarch);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(
					"Off by default since 53j (it can look choppy as you move).\n"
					"On: where the screen tracer finds nothing, the reflected ray is followed through Dynamic Cubemaps'\n"
					"capture (it remembers where everything it saw is), so banks, trees and buildings that are off screen still\n"
					"show up in the water, softer than on-screen ones (the capture is 128 pixels per side). Magenta in the debug view.\n"
					"Off: those places fall back to the cubemap.");
			// (53h)
			ImGui::Indent();
			ImGui::BeginDisabled(!s.WaterReflChainMarch);
			ImGui::Checkbox("Cubemap March: Clean Edges", &s.WaterReflChainMarchClean);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(
					"On (default): the march no longer shows blocky shapes that are not there. It drops capture pixels on outlines\n"
					"(half tree, half sky: their stored distance is a mix that floats behind the tree, which made dark tree-like\n"
					"blocks on the sky's reflection and white sky blobs on dark water), fades its hits in by how well they fit\n"
					"instead of all-or-nothing, and takes a smoothed colour, so nothing flips on and off as you move. With RT\n"
					"Reflections on, the march only answers where the ray had no answer (a ray that saw sky keeps the sky).\n"
					"Off: as in 53g (for comparing).");
			ImGui::EndDisabled();
			ImGui::Unindent();
			ImGui::Checkbox("Choose Cubemap by Parallax (+ interior fix)", &s.WaterReflChainParallax);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(
					"On (default): for what is left, the water uses Dynamic Cubemaps where its content is far compared with the\n"
					"water's distance (or is sky) - it would look in the right place - and the game's small cubemap (distant land\n"
					"and sky only) where Dynamic Cubemaps would put near banks and trees at the wrong spot on far water.\n"
					"Indoors the game's cubemap is never mixed in (it is not drawn there; 53d still mixed it into water farther\n"
					"than about 15 m). Blue / purple in the debug view.\n"
					"Off: as in 53d (Dynamic Cubemaps near, the game's cubemap from about 15 m on, also indoors).");
			// (53j)
			ImGui::Checkbox("Off-screen Distant Reflections: Use Capture", &s.WaterReflChainDistantCapture);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(
					"On (default): distant cliffs and mountains stay in the water when you look down and they leave the screen.\n"
					"Dynamic Cubemaps forgets the colour of anything farther than about 30 m once it is off screen (it fades it out\n"
					"and fills the gap with a blur of the game's small cubemap, which has only sky and far land). Now the water uses\n"
					"the colour Dynamic Cubemaps last saw there instead. The game's small cubemap is used only where nothing was ever\n"
					"seen, for far land (past the loaded area) on far water, and where Dynamic Cubemaps' content is so near that it\n"
					"would show up far from its real place. With Cubemap March on, a ray-traced ray that found nothing no longer stops\n"
					"the march where Dynamic Cubemaps saw land in that direction (the water ray's range ends at about 230 m).\n"
					"Off: as in 53i.");
			ImGui::EndDisabled();
			ImGui::Unindent();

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
			ImGui::BeginDisabled(ChainActive());  // (53e)
			if (ImGui::Combo("Angle Fade", &fade, kFades, IM_ARRAYSIZE(kFades)))
				s.WaterReflAngleFade = static_cast<uint32_t>(fade);
			ImGui::EndDisabled();
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(ChainActive() ?
										   "The chain takes over; your value is kept.\n"
										   "(While the Water Reflection Chain is on, the water uses Fresnel Only: each step of the chain\n"
										   "already says how sure it is. Your choice applies again when the chain is off.)" :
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
					"With the Water Reflection Chain on (53e): magenta = cubemap march, blue = Dynamic Cubemaps,\n"
					"purple = the game's small cubemap, and a pixel-share readout below.\n"
					"(53f) Ray-traced reflections on: yellow = a ray-traced hit coloured from the screen, orange = a ray-traced hit with its\n"
					"own material colour (off screen or hidden on screen). Not saved.");
			if (s.WaterReflDebug) {
				if (ChainActive()) {
					ImGui::TextDisabled("yellow = ray-traced hit seen on screen, orange = ray-traced hit (its own material colour), green = screen hit, cyan = sky hit,");
					ImGui::TextDisabled("(53p) clean path: pink = remembered screen colour, blue = only the capture's colour, purple = nothing hit (game cube)");
					ImGui::TextDisabled("magenta = cubemap march, blue = Dynamic Cubemaps, purple = game cubemap, grey = angle fade 0");
					// (53e) Pixel-share readout: the water pixels of the SSR image (half resolution with iReflectionResolutionDivider=2),
					// weighted as the water will blend them (the Angle Fade on flat water; the water's own distance fade not included).
					const auto& t = g_counterTotals;
					const double total = t[7];
					const uint32_t frame = globals::state->frameCount;
					if (g_counterResultFrame != UINT32_MAX && frame - g_counterResultFrame < 30u && total > 0.0) {
						auto pct = [&](uint32_t i) { return 100.0 * t[i] / total; };
						ImGui::Text("Share of the water (%.0f px): ray-traced %.0f%%, screen hit %.0f%%, sky hit %.0f%%, cubemap march %.0f%%", total, pct(6), pct(0), pct(1), pct(2));
						ImGui::Text("  rest from the cubemap: Dynamic Cubemaps %.0f%%, game cubemap %.0f%%; no weight %.0f%%", pct(3), pct(4), pct(5));
						// (53j) What the ray-traced layer itself answered (before the chain's blending; zero while RT water is off).
						if (t[8] + t[9] + t[10] + t[11] + t[12] + t[13] > 0.0) {
							ImGui::Text("  RT water rays: coloured from the screen %.0f%%, remembered colour %.0f%%, material colour %.0f%%, no colour %.0f%% (hit, hidden, no material),",
								pct(8), pct(13), pct(9), pct(12));
							ImGui::Text("                 found nothing (sky / range end) %.0f%%, no ray near the pixel %.0f%%", pct(11), pct(10));
							if (auto _tt = Util::HoverTooltipWrapper())
								ImGui::TextUnformatted(
									"Per water pixel, what the ray-traced layer answered on its own (yellow / orange in the debug view are the first two).\n"
									"Material colour 0% everywhere means the off-screen colour is not available (F11 > Ray Tracing > Reflections >\n"
									"Advanced > Reflections: Capture Materials and Off-screen Hit Color = Material). No ray near the pixel: the trail case that Water: Fill Newly\n"
									"Uncovered Water fixes.");
						}
					} else {
						// (53p) Why there is no number: separate states instead of one message for all of them.
						const bool ssrRecent = g_ssrFrame != UINT32_MAX && frame - g_ssrFrame < 60u;
						const bool boundRecent = g_counterBoundFrame != UINT32_MAX && frame - g_counterBoundFrame < 60u;
						const bool resultRecent = g_counterResultFrame != UINT32_MAX && frame - g_counterResultFrame < 30u;
						if (g_counterFailed)
							ImGui::TextDisabled("Share of the water: - (the counter could not be created; see CommunityShaders.log)");
						else if (!ssrRecent)
							ImGui::TextDisabled("Share of the water: - (no water SSR pass in the last second: no reflecting water in view, or a loading screen)");
						else if (!boundRecent)
							ImGui::TextDisabled("Share of the water: - (the water SSR pass ran but the counter was not bound for it)");
						else if (g_counterDisplacedFrame != UINT32_MAX && frame - g_counterDisplacedFrame < 60u)
							ImGui::TextDisabled("Share of the water: - (the counter was bound but taken off its slot before the draw ended: it cannot count here; logged once)");
						else if (!resultRecent)
							ImGui::TextDisabled("Share of the water: - (counting; no GPU readback yet)");
						else
							ImGui::TextDisabled("Share of the water: - (the counter was bound and read back, but counted 0 water pixels)");
					}
					// (53p) The sub-views of the clean path (RT water on with Water: One Clean Path).
					{
						const char* kModes[4] = { "Source", "RT Hit Type", "RT Hit Distance", "Owner" };
						int mode = static_cast<int>(std::min(g_rtDebugMode, 3u));
						if (ImGui::Combo("Water Debug Sub-view", &mode, kModes, 4))
							g_rtDebugMode = static_cast<uint32_t>(std::clamp(mode, 0, 3));
						if (auto _tt = Util::HoverTooltipWrapper())
							ImGui::TextUnformatted(
								"Not saved. Only with ray-traced water reflections and F11 > Ray Tracing > Reflections > Water: One Clean Path on; drawn by the\n"
								"water itself (after the water pass, nothing covers it).\n"
								"Source: yellow = the reflected point is visible on screen (screen colour), pink = the colour remembered from the screen\n"
								"(Dynamic Cubemaps' capture at that very point), orange = its own shading, blue = only the capture's colour in that direction,\n"
								"purple = the ray found nothing: the game's own cube (far LOD and sky).\n"
								"RT Hit Type: white = static, green = object, cyan = cut-out (leaves), violet = character, brown = terrain, blue = nothing hit,\n"
								"grey = no water ray near the pixel.\n"
								"RT Hit Distance: green (64 units) to red (16384 units and more), blue = nothing hit, grey = no water ray.\n"
								"Owner: the same colours as F11 > Ray Tracing > Reflections > Diagnostics > Reflection Debug View > Reflection Owner (works with\n"
								"or without ray-traced water; needs the Water Reflection Chain): green = screen tracer, yellow / pink / orange = RT screen / remembered /\n"
								"shaded, cyan = cubemap march (position-matched), blue = dynamic cubemap, purple = engine cube or sky, grey = no reflection weight;\n"
								"brightness = the water's Fresnel.");
					}
				} else {
					ImGui::TextDisabled("green = screen hit, cyan = sky hit, blue = cubemap, grey = angle fade 0");
					ImGui::TextDisabled("(pixel-share readout: needs the Water Reflection Chain on)");
				}
			}
			ImGui::TreePop();
		}
	}
}
