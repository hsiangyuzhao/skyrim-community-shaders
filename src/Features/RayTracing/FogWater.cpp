// (R8, specs\spec-r6-r8.md 4.2 / 4.3) "New Rules: Fog This Frame" and "New Rules: Water This Frame": the parts that are Ray Tracing's own.
//
// Fog: Exponential Height Fog publishes this frame's grid in its EarlyPrepass (before Ray Tracing's prepass) and runs its passes after
// FinishPrepass; PrepareFogGrid (RayTracing.cpp) traces that grid with three lights + the rest ratio (TraceFogCS kFlagRest), and the Backend
// submits the fog list right behind the point lights (before RTAO and reflections), so AcquireFogTrace reads this frame's set.
//
// Water: this frame's water surface is drawn before the trace (Unreal's Single Layer Water depth prepass is the precedent: the water surface known
// before its shading pass), from the engine's own water shapes (TESWaterSystem::waterObjects: the loaded water, not distant LOD water) with their
// index buffers and a copy of their vertex positions, tested against the depth prepass. The fog list then traces the water's own four strongest lights
// at the water point (normal up, TraceFogCS FOG_WATER) and the water draws read them in the same frame behind the fog fence (Water.hlsl
// RayTracing/WaterOwnLights.hlsli, t120 / t121). The vertex waves are not reproduced (Water.hlsl's 2 % + 4 u tolerance, spec 4.3.4).
#include "Features/RayTracing.h"

#include "State.h"
#include "Utils/D3D.h"

namespace
{
	/// WaterSurfaceDraw.hlsl WaterSurfaceCB.
	struct WaterSurfaceConstants
	{
		float rows[3][4]{};          // object to camera-relative: rotation row x scale, translation minus the camera position
		std::uint32_t format[4]{};  // stride, position offset, full precision, first byte in the vertex copy
	};
	static_assert(sizeof(WaterSurfaceConstants) == 64);  // four float4 rows of the cbuffer (copied with memcpy: no alignment needed)
	constexpr std::uint32_t kWaterVerticesMaxBytes = 64u << 20;  // the vertex copy's cap (water shapes past it are skipped, counted)
}

bool RayTracing::FogThisFrameWanted() const
{
	return loaded && settings.Enabled && FamilyRuns(Family::kFogThisFrame);
}

bool RayTracing::WaterThisFrameWanted() const
{
	return loaded && settings.Enabled && FamilyRuns(Family::kWaterThisFrame);
}

void RayTracing::PrepareFogInput(RayTracingRT::FrameInput& a_input, bool a_sun)
{
	PrepareFogGrid(a_input, a_sun);  // (49b; R8 Fog This Frame)
	PrepareWaterInput(a_input);      // (R8 Water This Frame)
}

bool RayTracing::EnsureWaterSurfaceShaders()
{
	if (waterSurfFailed)
		return false;
	if (waterSurfVS && waterSurfPS)
		return true;
	if (!waterSurfVS)
		waterSurfVS.attach(static_cast<ID3D11VertexShader*>(Util::CompileShader(L"Data\\Shaders\\RayTracing\\WaterSurfaceDraw.hlsl", {}, "vs_5_0", "VSMain")));
	if (!waterSurfPS)
		waterSurfPS.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\RayTracing\\WaterSurfaceDraw.hlsl", {}, "ps_5_0", "PSMain")));
	auto* device = globals::d3d::device;
	if (waterSurfVS && waterSurfPS && device && !waterSurfCB) {
		D3D11_BUFFER_DESC cb{};
		cb.ByteWidth = sizeof(WaterSurfaceConstants);
		cb.Usage = D3D11_USAGE_DYNAMIC;
		cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		D3D11_RASTERIZER_DESC rs{};
		rs.FillMode = D3D11_FILL_SOLID;
		rs.CullMode = D3D11_CULL_NONE;  // the water seen from below too
		rs.DepthClipEnable = TRUE;
		if (FAILED(device->CreateBuffer(&cb, nullptr, waterSurfCB.put())) || FAILED(device->CreateRasterizerState(&rs, waterSurfRS.put()))) {
			waterSurfCB = nullptr;
			waterSurfRS = nullptr;
		}
	}
	if (!waterSurfVS || !waterSurfPS || !waterSurfCB || !waterSurfRS) {
		logger::warn("[RayTracing] Water This Frame: WaterSurfaceDraw.hlsl or its state could not be made; the water keeps the old path");
		waterSurfFailed = true;
		return false;
	}
	return true;
}

void RayTracing::PrewarmWaterSurface(std::uint32_t& io_m, std::uint32_t& io_n)
{
	// (R8) One prewarm key while Water This Frame is switched on: the surface pass's VS / PS (device calls only, no immediate context).
	if (!loaded || !settings.NewRuleWaterThisFrame)
		return;
	++io_m;
	io_n += EnsureWaterSurfaceShaders() ? 1u : 0u;
}

bool RayTracing::DrawWaterSurface(std::uint32_t a_width, std::uint32_t a_height)
{
	waterSurfShapes = waterSurfSkipped = 0;
	auto* context = globals::d3d::context;
	auto* device = globals::d3d::device;
	auto* system = RE::TESWaterSystem::GetSingleton();
	if (!context || !device || !EnsureWaterSurfaceShaders() || !backend.WaterSurfaceUAV() || !backend.DepthMaskSRV())
		return false;

	// The shapes and their vertex bytes (copied into one raw buffer: engine vertex buffers have no shader view).
	struct Shape
	{
		ID3D11Buffer* vb;
		ID3D11Buffer* ib;
		std::uint32_t bytes, offset, indices;
		WaterSurfaceConstants c;
	};
	std::vector<Shape> shapes;
	std::uint32_t total = 0;
	const float4 camera = globals::game::frameBufferCached.GetCameraPosAdjust(0);
	if (system) {
		for (const auto& object : system->waterObjects) {
			auto* shape = object ? object->shape.get() : nullptr;
			if (!shape || shape->GetFlags().any(RE::NiAVObject::Flag::kHidden))
				continue;
			auto& g = shape->GetGeometryRuntimeData();
			auto* rd = g.rendererData;
			auto desc = g.vertexDesc;
			const std::uint32_t triangles = shape->GetTrishapeRuntimeData().triangleCount;
			if (!rd || !rd->vertexBuffer || !rd->indexBuffer || triangles == 0 || !desc.HasFlag(RE::BSGraphics::Vertex::Flags::VF_VERTEX)) {
				++waterSurfSkipped;
				continue;
			}
			auto* vb = reinterpret_cast<ID3D11Buffer*>(rd->vertexBuffer);
			D3D11_BUFFER_DESC vbDesc{};
			vb->GetDesc(&vbDesc);
			const std::uint32_t stride = desc.GetSize();
			const std::uint32_t bytes = (vbDesc.ByteWidth + 15u) & ~15u;
			if (stride == 0 || stride % 4u != 0u || vbDesc.ByteWidth == 0 || total + bytes > kWaterVerticesMaxBytes) {
				++waterSurfSkipped;
				continue;
			}
			Shape s{ vb, reinterpret_cast<ID3D11Buffer*>(rd->indexBuffer), vbDesc.ByteWidth, total, triangles * 3u, {} };
			const auto& w = shape->world;
			for (int r = 0; r < 3; ++r) {
				s.c.rows[r][0] = w.rotate.entry[r][0] * w.scale;
				s.c.rows[r][1] = w.rotate.entry[r][1] * w.scale;
				s.c.rows[r][2] = w.rotate.entry[r][2] * w.scale;
			}
			s.c.rows[0][3] = w.translate.x - camera.x;
			s.c.rows[1][3] = w.translate.y - camera.y;
			s.c.rows[2][3] = w.translate.z - camera.z;
			s.c.format[0] = stride;
			s.c.format[1] = desc.GetAttributeOffset(RE::BSGraphics::Vertex::Attribute::VA_POSITION);
			s.c.format[2] = desc.HasFlag(RE::BSGraphics::Vertex::Flags::VF_FULLPREC) ? 1u : 0u;
			s.c.format[3] = total;
			shapes.push_back(s);
			total += bytes;
		}
	}

	// Unbind the water draws' views of the surface before it is written (the D3D11 runtime would drop them anyway), and wait for any fog list
	// that still reads it (the S2.1f wait normally took it at the frame start: a no-op then).
	BindWaterOwn(context, false);
	if (const std::uint64_t fogWait = backend.PendingFogWait(); fogWait != 0)
		backend.WaitForFog(fogWait);
	const UINT none[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
	context->ClearUnorderedAccessViewUint(backend.WaterSurfaceUAV(), none);
	waterSurfFrame = globals::state->frameCount;
	if (shapes.empty())
		return true;

	if (!waterSurfVertices || waterSurfVerticesBytes < total) {
		const std::uint32_t bytes = std::min(std::max(total, waterSurfVerticesBytes * 2u), kWaterVerticesMaxBytes);
		waterSurfVertices = nullptr;
		waterSurfVerticesSRV = nullptr;
		waterSurfVerticesBytes = 0;
		D3D11_BUFFER_DESC bd{};
		bd.ByteWidth = std::max(bytes, total);
		bd.Usage = D3D11_USAGE_DEFAULT;
		bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
		D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
		sd.Format = DXGI_FORMAT_R32_TYPELESS;
		sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
		sd.BufferEx.NumElements = bd.ByteWidth / 4u;
		sd.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
		if (FAILED(device->CreateBuffer(&bd, nullptr, waterSurfVertices.put())) ||
			FAILED(device->CreateShaderResourceView(waterSurfVertices.get(), &sd, waterSurfVerticesSRV.put()))) {
			waterSurfVertices = nullptr;
			waterSurfVerticesSRV = nullptr;
			logger::warn("[RayTracing] Water This Frame: could not create the vertex copy ({} bytes); no water surface", bd.ByteWidth);
			waterSurfSkipped += static_cast<std::uint32_t>(shapes.size());
			return true;
		}
		waterSurfVerticesBytes = bd.ByteWidth;
	}
	for (const auto& s : shapes) {
		const D3D11_BOX box{ 0, 0, 0, s.bytes, 1, 1 };
		context->CopySubresourceRegion(waterSurfVertices.get(), 0, s.offset, 0, 0, s.vb, 0, &box);
	}

	// Save the state this pass touches (the engine's state cache must find it unchanged), draw, restore.
	winrt::com_ptr<ID3D11InputLayout> savedLayout;
	D3D11_PRIMITIVE_TOPOLOGY savedTopology{};
	winrt::com_ptr<ID3D11Buffer> savedIB;
	DXGI_FORMAT savedIBFormat{};
	UINT savedIBOffset = 0;
	winrt::com_ptr<ID3D11VertexShader> savedVS;
	winrt::com_ptr<ID3D11GeometryShader> savedGS;
	winrt::com_ptr<ID3D11HullShader> savedHS;
	winrt::com_ptr<ID3D11DomainShader> savedDS;
	winrt::com_ptr<ID3D11PixelShader> savedPS;
	ID3D11Buffer* savedVSCB[1]{};
	ID3D11Buffer* savedVSFrameCB[1]{};
	ID3D11ShaderResourceView* savedVSSRV[1]{};
	ID3D11ShaderResourceView* savedPSSRV[1]{};
	winrt::com_ptr<ID3D11RasterizerState> savedRS;
	D3D11_VIEWPORT savedViewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
	UINT savedViewportCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
	ID3D11RenderTargetView* savedRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
	winrt::com_ptr<ID3D11DepthStencilView> savedDSV;
	context->IAGetInputLayout(savedLayout.put());
	context->IAGetPrimitiveTopology(&savedTopology);
	context->IAGetIndexBuffer(savedIB.put(), &savedIBFormat, &savedIBOffset);
	context->VSGetShader(savedVS.put(), nullptr, nullptr);
	context->GSGetShader(savedGS.put(), nullptr, nullptr);
	context->HSGetShader(savedHS.put(), nullptr, nullptr);
	context->DSGetShader(savedDS.put(), nullptr, nullptr);
	context->PSGetShader(savedPS.put(), nullptr, nullptr);
	context->VSGetConstantBuffers(0, 1, savedVSCB);
	context->VSGetConstantBuffers(12, 1, savedVSFrameCB);
	context->VSGetShaderResources(0, 1, savedVSSRV);
	context->PSGetShaderResources(1, 1, savedPSSRV);
	context->RSGetState(savedRS.put());
	context->RSGetViewports(&savedViewportCount, savedViewports);
	context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, savedRTVs, savedDSV.put());

	const D3D11_VIEWPORT viewport{ 0.0f, 0.0f, static_cast<float>(a_width), static_cast<float>(a_height), 0.0f, 1.0f };
	ID3D11Buffer* frameCB = *globals::game::perFrame.get();
	ID3D11Buffer* cb = waterSurfCB.get();
	ID3D11ShaderResourceView* vertices = waterSurfVerticesSRV.get();
	ID3D11ShaderResourceView* depth = backend.DepthMaskSRV();
	ID3D11UnorderedAccessView* surface = backend.WaterSurfaceUAV();
	context->IASetInputLayout(nullptr);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	context->VSSetShader(waterSurfVS.get(), nullptr, 0);
	context->GSSetShader(nullptr, nullptr, 0);
	context->HSSetShader(nullptr, nullptr, 0);
	context->DSSetShader(nullptr, nullptr, 0);
	context->PSSetShader(waterSurfPS.get(), nullptr, 0);
	context->VSSetConstantBuffers(0, 1, &cb);
	context->VSSetConstantBuffers(12, 1, &frameCB);
	context->VSSetShaderResources(0, 1, &vertices);
	context->PSSetShaderResources(1, 1, &depth);
	context->RSSetState(waterSurfRS.get());
	context->RSSetViewports(1, &viewport);
	context->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, 1, &surface, nullptr);
	for (const auto& s : shapes) {
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (FAILED(context->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
			++waterSurfSkipped;
			continue;
		}
		std::memcpy(mapped.pData, &s.c, sizeof(s.c));
		context->Unmap(cb, 0);
		context->IASetIndexBuffer(s.ib, DXGI_FORMAT_R16_UINT, 0);
		context->DrawIndexed(s.indices, 0, 0);
		++waterSurfShapes;
	}

	ID3D11UnorderedAccessView* nullUav = nullptr;
	context->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, 1, &nullUav, nullptr);
	context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, savedRTVs, savedDSV.get());
	context->IASetInputLayout(savedLayout.get());
	context->IASetPrimitiveTopology(savedTopology);
	context->IASetIndexBuffer(savedIB.get(), savedIBFormat, savedIBOffset);
	context->VSSetShader(savedVS.get(), nullptr, 0);
	context->GSSetShader(savedGS.get(), nullptr, 0);
	context->HSSetShader(savedHS.get(), nullptr, 0);
	context->DSSetShader(savedDS.get(), nullptr, 0);
	context->PSSetShader(savedPS.get(), nullptr, 0);
	context->VSSetConstantBuffers(0, 1, savedVSCB);
	context->VSSetConstantBuffers(12, 1, savedVSFrameCB);
	context->VSSetShaderResources(0, 1, savedVSSRV);
	context->PSSetShaderResources(1, 1, savedPSSRV);
	context->RSSetState(savedRS.get());
	context->RSSetViewports(savedViewportCount, savedViewports);
	for (auto* rtv : savedRTVs)
		if (rtv)
			rtv->Release();
	for (IUnknown* object : std::initializer_list<IUnknown*>{ savedVSCB[0], savedVSFrameCB[0], savedVSSRV[0], savedPSSRV[0] })
		if (object)
			object->Release();
	return true;
}

void RayTracing::PrepareWaterInput(RayTracingRT::FrameInput& a_input)
{
	if (!globals::state)
		return;
	const auto* point = a_input.pointLights;
	const std::uint32_t width = a_input.renderWidth, height = a_input.renderHeight;
	if (!WaterThisFrameWanted() || !point || width == 0 || height == 0)
		return;
	if (!backend.EnsureWaterOwnTextures(width, height) || !DrawWaterSurface(width, height) || waterSurfShapes == 0)
		return;
	const std::uint32_t frame = globals::state->frameCount;
	if (!a_input.fog) {
		// No fog this frame: the list carries the water alone.
		fogInput.sun = fogInput.lights = false;
		fogInput.thisFrame = false;
		fogInput.alpha = point->alpha;
		fogInput.set = frame & 1u;
		a_input.fog = &fogInput;
	}
	auto& c = fogInput.waterConstants;
	c = {};
	std::memcpy(c.invViewProj, a_input.constants.invViewProj, sizeof(c.invViewProj));
	c.grid[3] = (Util::IsInterior() ? RayTracingRT::kFogFlagInterior : 0u) | (NewRayStart() ? RayTracingRT::kFogFlagRayStart : 0u) |
	            (NewCharacterTable() ? RayTracingRT::kFogFlagCharTable : 0u);
	c.camera[3] = static_cast<float>(frame % 65536u);
	std::copy_n(point->constants.rect, 4, c.rect);
	c.lights[0] = static_cast<float>(point->scan);
	c.lights[1] = 2048.0f;  // RayTracing.cpp kHandOffBand (read only by the fog's trust; not by the water kernel)
	c.lights[2] = 2.0f;  // the old start offset (units), without R1
	c.lights[3] = point->constants.bounds[2];
	c.bounds[0] = point->constants.bounds[0];
	c.bounds[1] = point->constants.bounds[1];
	c.renderSize[0] = static_cast<float>(width);
	c.renderSize[1] = static_cast<float>(height);
	c.renderSize[2] = 1.0f / static_cast<float>(width);
	c.renderSize[3] = 1.0f / static_cast<float>(height);
	fogInput.water = true;
}

void RayTracing::BindWaterOwn(ID3D11DeviceContext* a_context, bool a_on)
{
	if (!a_context || (!a_on && !waterOwnBound))
		return;
	ID3D11ShaderResourceView* views[2] = { a_on ? backend.WaterOwnSRV() : nullptr, a_on ? backend.WaterSurfaceSRV() : nullptr };
	a_context->PSSetShaderResources(120, 2, views);
	waterOwnBound = a_on;
}

std::string RayTracing::R8StatusDetail(Family a_family) const
{
	if (!globals::state)
		return {};
	const std::uint32_t frame = globals::state->frameCount;
	if (a_family == Family::kFogThisFrame) {
		if (fogAgeLast < 0)
			return "The fog read no ray-traced lights or sun last frame (volumetric fog off, or none of its RT options on).";
		return fogAgeLast == 0 ? "The fog reads this frame's rays (age 0)." : "The fog read last frame's rays (age 1).";
	}
	if (a_family == Family::kWaterThisFrame) {
		if (waterSurfFrame == UINT32_MAX || frame - waterSurfFrame > 2u)
			return "No water surface drawn recently (no point-light frame).";
		return std::format("Water surface: {} shape(s) drawn, {} skipped (no buffers or unknown vertex format); own lights traced: {}.", waterSurfShapes,
			waterSurfSkipped, waterOwnFrame != UINT32_MAX && frame - waterOwnFrame <= 2u ? "yes" : "no");
	}
	return {};
}
