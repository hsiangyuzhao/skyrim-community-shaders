// The GPU side of src/Utils/LightShadowCache.cpp on this machine's device, with the shader files the plugin compiles (LightShadowCache.hlsl,
// LightShadowCacheCS.hlsl) and the same calls: is the light's map the same, bit by bit, as when everything is drawn into it?
//   quiet frames   clear the slice, copy the kept map over it, draw what moves
//   changed frames clear the changed parts of the kept map, draw into it what touches them, draw what moves into the slice, join the two
//   both for one view (spot) and two (omni: upper and lower half), 16 bit and 32 bit depth, with the game's kind of depth bias
// and does the self-check's comparison count a planted difference, and only that, in the right place.
// Build (x64 Native Tools prompt, in the repo): cl /std:c++20 /EHsc /O2 /W4 /WX /nologo tools\light_shadow_gpu_test.cpp && light_shadow_gpu_test.exe package\Shaders
#define NOMINMAX
#include <d3d11.h>
#include <d3dcompiler.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#pragma comment(lib, "d3d11")
#pragma comment(lib, "d3dcompiler")

using Microsoft::WRL::ComPtr;

namespace
{
	int g_failures = 0;
	void Check(bool a_ok, const char* a_what)
	{
		if (!a_ok && ++g_failures <= 20)
			std::printf("FAIL %s\n", a_what);
	}
	void Must(HRESULT a_result, const char* a_what)
	{
		if (FAILED(a_result)) {
			std::printf("FAIL %s: %08lX\n", a_what, static_cast<unsigned long>(a_result));
			std::exit(2);
		}
	}

	ComPtr<ID3D11Device> g_device;
	ComPtr<ID3D11DeviceContext> g_context;

	ComPtr<ID3DBlob> Compile(const std::wstring& a_file, const char* a_define, const char* a_model)
	{
		const D3D_SHADER_MACRO macros[] = { { a_define, "" }, { nullptr, nullptr } };
		ComPtr<ID3DBlob> code, errors;
		const HRESULT result = D3DCompileFromFile(a_file.c_str(), macros, nullptr, "main", a_model, D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS, 0, &code, &errors);
		if (errors)
			std::printf("%s\n", static_cast<const char*>(errors->GetBufferPointer()));
		Must(result, "compile");
		return code;
	}

	struct Vertex
	{
		float x, y, z, w;
	};
	struct Shape  // a few triangles inside a square of the view
	{
		float x, y, size;
		std::uint32_t view;
		std::vector<Vertex> triangles;
	};

	constexpr const char* kShapeVS = "float4 main(float4 p : POSITION) : SV_Position { return p; }";

	struct Rig
	{
		int size, views;
		DXGI_FORMAT resource, target, view;
		ComPtr<ID3D11Texture2D> slices, kept, whole, staging;
		ComPtr<ID3D11DepthStencilView> sliceDSV, keptDSV, wholeDSV;
		ComPtr<ID3D11ShaderResourceView> keptSRV, wholeSRV;
		ComPtr<ID3D11VertexShader> shapeVS, coverVS;
		ComPtr<ID3D11PixelShader> joinPS;
		ComPtr<ID3D11ComputeShader> compareCS;
		ComPtr<ID3D11InputLayout> layout;
		ComPtr<ID3D11DepthStencilState> lessEqual, always, less;
		ComPtr<ID3D11RasterizerState> bias, scissor, noScissor;
		ComPtr<ID3D11Buffer> vertices, counts, readBack, tileCB;
		ComPtr<ID3D11UnorderedAccessView> countsUAV;

		static constexpr UINT kSlice = 2;

		Rig(const std::wstring& a_folder, int a_size, int a_views, bool a_wide) :
			size(a_size), views(a_views), resource(a_wide ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_R16_TYPELESS), target(a_wide ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_D16_UNORM),
			view(a_wide ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R16_UNORM)
		{
			CD3D11_TEXTURE2D_DESC desc(resource, size, size, 4, 1, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
			Must(g_device->CreateTexture2D(&desc, nullptr, &slices), "slices");
			desc.ArraySize = 1;
			Must(g_device->CreateTexture2D(&desc, nullptr, &kept), "kept");
			Must(g_device->CreateTexture2D(&desc, nullptr, &whole), "whole");
			CD3D11_TEXTURE2D_DESC stagingDesc(resource, size, size, 1, 1, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
			Must(g_device->CreateTexture2D(&stagingDesc, nullptr, &staging), "staging");
			const CD3D11_DEPTH_STENCIL_VIEW_DESC sliceDesc(D3D11_DSV_DIMENSION_TEXTURE2DARRAY, target, 0, kSlice, 1), oneDesc(D3D11_DSV_DIMENSION_TEXTURE2D, target);
			Must(g_device->CreateDepthStencilView(slices.Get(), &sliceDesc, &sliceDSV), "slice view");
			Must(g_device->CreateDepthStencilView(kept.Get(), &oneDesc, &keptDSV), "kept view");
			Must(g_device->CreateDepthStencilView(whole.Get(), &oneDesc, &wholeDSV), "whole view");
			const CD3D11_SHADER_RESOURCE_VIEW_DESC viewDesc(D3D11_SRV_DIMENSION_TEXTURE2D, view, 0, 1);
			Must(g_device->CreateShaderResourceView(kept.Get(), &viewDesc, &keptSRV), "kept read view");
			Must(g_device->CreateShaderResourceView(whole.Get(), &viewDesc, &wholeSRV), "whole read view");

			ComPtr<ID3DBlob> code, errors;
			Must(D3DCompile(kShapeVS, std::strlen(kShapeVS), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &code, &errors), "shape shader");
			Must(g_device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shapeVS), "shape shader");
			const D3D11_INPUT_ELEMENT_DESC element{ "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 };
			Must(g_device->CreateInputLayout(&element, 1, code->GetBufferPointer(), code->GetBufferSize(), &layout), "layout");
			code = Compile(a_folder + L"\\LightShadowCache.hlsl", "VSHADER", "vs_5_0");
			Must(g_device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &coverVS), "cover shader");
			code = Compile(a_folder + L"\\LightShadowCache.hlsl", "PSHADER", "ps_5_0");
			Must(g_device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &joinPS), "join shader");
			code = Compile(a_folder + L"\\LightShadowCacheCS.hlsl", "COMPUTESHADER", "cs_5_0");
			Must(g_device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &compareCS), "compare shader");

			CD3D11_DEPTH_STENCIL_DESC depth(D3D11_DEFAULT);
			depth.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
			Must(g_device->CreateDepthStencilState(&depth, &lessEqual), "state");
			depth.DepthFunc = D3D11_COMPARISON_ALWAYS;
			Must(g_device->CreateDepthStencilState(&depth, &always), "state");
			depth.DepthFunc = D3D11_COMPARISON_LESS;
			Must(g_device->CreateDepthStencilState(&depth, &less), "state");
			CD3D11_RASTERIZER_DESC raster(D3D11_DEFAULT);
			raster.CullMode = D3D11_CULL_NONE;
			Must(g_device->CreateRasterizerState(&raster, &noScissor), "state");
			raster.DepthBias = 40;
			raster.SlopeScaledDepthBias = 2.5f;
			Must(g_device->CreateRasterizerState(&raster, &bias), "state");
			raster.DepthBias = 0;
			raster.SlopeScaledDepthBias = 0.0f;
			raster.ScissorEnable = TRUE;
			Must(g_device->CreateRasterizerState(&raster, &scissor), "state");

			const CD3D11_BUFFER_DESC vertexDesc(1 << 20, D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
			Must(g_device->CreateBuffer(&vertexDesc, nullptr, &vertices), "vertices");
			const CD3D11_BUFFER_DESC countsDesc(32, D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS);
			const CD3D11_BUFFER_DESC readDesc(32, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ), tileDesc(16, D3D11_BIND_CONSTANT_BUFFER);
			Must(g_device->CreateBuffer(&countsDesc, nullptr, &counts), "counts");
			Must(g_device->CreateBuffer(&readDesc, nullptr, &readBack), "counts");
			Must(g_device->CreateBuffer(&tileDesc, nullptr, &tileCB), "tile");
			const CD3D11_UNORDERED_ACCESS_VIEW_DESC uav(D3D11_UAV_DIMENSION_BUFFER, DXGI_FORMAT_R32_TYPELESS, 0, 8, 0, D3D11_BUFFER_UAV_FLAG_RAW);
			Must(g_device->CreateUnorderedAccessView(counts.Get(), &uav, &countsUAV), "counts view");
		}

		D3D11_VIEWPORT Viewport(std::uint32_t a_view) const
		{
			const float height = static_cast<float>(size) / static_cast<float>(views);
			return { 0.0f, height * static_cast<float>(a_view), static_cast<float>(size), height, 0.0f, 1.0f };
		}
		D3D11_RECT RectOf(const Shape& a_shape) const
		{
			const auto vp = Viewport(a_shape.view);
			const auto x = [&vp](float v) { return vp.TopLeftX + (v * 0.5f + 0.5f) * vp.Width; };
			const auto y = [&vp](float v) { return vp.TopLeftY + (0.5f - v * 0.5f) * vp.Height; };
			const auto clampX = [&](float v) { return static_cast<LONG>(std::clamp(v, 0.0f, vp.Width)); };
			const auto clampY = [&](float v) { return static_cast<LONG>(std::clamp(v, vp.TopLeftY, vp.TopLeftY + vp.Height)); };
			return { clampX(x(a_shape.x - a_shape.size) - 2), clampY(y(a_shape.y + a_shape.size) - 2), clampX(x(a_shape.x + a_shape.size) + 3), clampY(y(a_shape.y - a_shape.size) + 3) };
		}
		void Draw(const std::vector<const Shape*>& a_shapes, ID3D11DepthStencilView* a_target)
		{
			g_context->OMSetRenderTargets(0, nullptr, a_target);
			g_context->OMSetDepthStencilState(lessEqual.Get(), 0);
			g_context->RSSetState(bias.Get());
			g_context->IASetInputLayout(layout.Get());
			g_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			g_context->VSSetShader(shapeVS.Get(), nullptr, 0);
			g_context->PSSetShader(nullptr, nullptr, 0);
			const UINT stride = sizeof(Vertex), offset = 0;
			g_context->IASetVertexBuffers(0, 1, vertices.GetAddressOf(), &stride, &offset);
			for (const auto* shape : a_shapes) {
				D3D11_MAPPED_SUBRESOURCE mapped{};
				Must(g_context->Map(vertices.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped), "map");
				std::memcpy(mapped.pData, shape->triangles.data(), shape->triangles.size() * sizeof(Vertex));
				g_context->Unmap(vertices.Get(), 0);
				const auto viewport = Viewport(shape->view);
				g_context->RSSetViewports(1, &viewport);
				g_context->Draw(static_cast<UINT>(shape->triangles.size()), 0);
			}
		}
		void BeginCover(ID3D11PixelShader* a_ps, ID3D11DepthStencilView* a_target, ID3D11DepthStencilState* a_depth, ID3D11RasterizerState* a_raster)
		{
			g_context->IASetInputLayout(nullptr);
			g_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			g_context->VSSetShader(coverVS.Get(), nullptr, 0);
			g_context->PSSetShader(a_ps, nullptr, 0);
			g_context->OMSetRenderTargets(0, nullptr, a_target);
			g_context->OMSetDepthStencilState(a_depth, 0);
			g_context->RSSetState(a_raster);
		}
		void ClearParts(const std::vector<D3D11_RECT>& a_parts)
		{
			const D3D11_VIEWPORT viewport{ 0.0f, 0.0f, static_cast<float>(size), static_cast<float>(size), 0.0f, 1.0f };
			BeginCover(nullptr, keptDSV.Get(), always.Get(), scissor.Get());
			g_context->RSSetViewports(1, &viewport);
			for (const auto& rect : a_parts) {
				g_context->RSSetScissorRects(1, &rect);
				g_context->Draw(3, 0);
			}
		}
		void Join()
		{
			for (int i = 0; i < views; ++i) {
				const auto viewport = Viewport(static_cast<std::uint32_t>(i));
				g_context->OMSetRenderTargets(0, nullptr, nullptr);
				BeginCover(joinPS.Get(), sliceDSV.Get(), less.Get(), noScissor.Get());
				g_context->PSSetShaderResources(0, 1, keptSRV.GetAddressOf());
				g_context->RSSetViewports(1, &viewport);
				g_context->Draw(3, 0);
				ID3D11ShaderResourceView* const none = nullptr;
				g_context->PSSetShaderResources(0, 1, &none);
			}
		}
		std::vector<std::uint8_t> Read(ID3D11Texture2D* a_texture, UINT a_slice)
		{
			g_context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, a_texture, a_slice, nullptr);
			D3D11_MAPPED_SUBRESOURCE mapped{};
			Must(g_context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped), "read");
			const std::size_t row = static_cast<std::size_t>(size) * (resource == DXGI_FORMAT_R32_TYPELESS ? 4 : 2);
			std::vector<std::uint8_t> bytes(row * size);
			for (int y = 0; y < size; ++y)
				std::memcpy(bytes.data() + row * y, static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch * static_cast<std::size_t>(y), row);
			g_context->Unmap(staging.Get(), 0);
			return bytes;
		}
		/// kept against whole, as the self-check compares them: tiles of 1024.
		std::vector<std::uint32_t> Compare()
		{
			const UINT zero[4]{};
			g_context->OMSetRenderTargets(0, nullptr, nullptr);
			g_context->ClearUnorderedAccessViewUint(countsUAV.Get(), zero);
			for (int y = 0; y < size; y += 1024)
				for (int x = 0; x < size; x += 1024) {
					const std::uint32_t tile[4] = { static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y), static_cast<std::uint32_t>(size), static_cast<std::uint32_t>(size) };
					g_context->UpdateSubresource(tileCB.Get(), 0, nullptr, tile, 0, 0);
					ID3D11ShaderResourceView* const both[2] = { keptSRV.Get(), wholeSRV.Get() };
					g_context->CSSetShader(compareCS.Get(), nullptr, 0);
					g_context->CSSetShaderResources(0, 2, both);
					g_context->CSSetUnorderedAccessViews(0, 1, countsUAV.GetAddressOf(), nullptr);
					g_context->CSSetConstantBuffers(0, 1, tileCB.GetAddressOf());
					g_context->Dispatch(128, 128, 1);
				}
			ID3D11ShaderResourceView* const none[2]{};
			ID3D11UnorderedAccessView* const noView = nullptr;
			g_context->CSSetShaderResources(0, 2, none);
			g_context->CSSetUnorderedAccessViews(0, 1, &noView, nullptr);
			g_context->CopyResource(readBack.Get(), counts.Get());
			D3D11_MAPPED_SUBRESOURCE mapped{};
			Must(g_context->Map(readBack.Get(), 0, D3D11_MAP_READ, 0, &mapped), "counts");
			std::vector<std::uint32_t> result(5);
			std::memcpy(result.data(), mapped.pData, 20);
			g_context->Unmap(readBack.Get(), 0);
			return result;
		}
	};

	Shape MakeShape(std::mt19937& a_rng, int a_views)
	{
		const auto f = [&a_rng](float a, float b) { return std::uniform_real_distribution<float>(a, b)(a_rng); };
		Shape shape{ f(-1, 1), f(-1, 1), f(0.01f, 0.3f), a_rng() % static_cast<unsigned>(a_views), {} };
		for (int i = 0; i < 40 * 3; ++i) {
			const float w = f(1.0f, 40.0f);  // perspective
			shape.triangles.push_back({ (shape.x + f(-1, 1) * shape.size) * w, (shape.y + f(-1, 1) * shape.size) * w, f(0.02f, 0.98f) * w, w });
		}
		return shape;
	}

	void Run(const std::wstring& a_folder, int a_size, int a_views, bool a_wide, int a_frames)
	{
		Rig rig(a_folder, a_size, a_views, a_wide);
		std::mt19937 rng(static_cast<unsigned>(a_size + a_views * 10 + a_wide));
		std::vector<Shape> still, moving;
		for (int i = 0; i < 120; ++i)
			still.push_back(MakeShape(rng, a_views));
		const auto all = [](const std::vector<Shape>& a_shapes) {
			std::vector<const Shape*> list;
			for (const auto& shape : a_shapes)
				list.push_back(&shape);
			return list;
		};
		g_context->ClearDepthStencilView(rig.keptDSV.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
		rig.Draw(all(still), rig.keptDSV.Get());
		int differing = 0, changed = 0;
		for (int frame = 0; frame < a_frames; ++frame) {
			moving.clear();
			for (unsigned i = rng() % 12; i > 0; --i)
				moving.push_back(MakeShape(rng, a_views));
			std::vector<D3D11_RECT> parts;
			if (frame % 3) {
				for (unsigned i = 1 + rng() % 4; i > 0; --i) {
					const std::size_t which = rng() % still.size();
					parts.push_back(rig.RectOf(still[which]));  // gone from the kept map
					still.erase(still.begin() + static_cast<std::ptrdiff_t>(which));
				}
				++changed;
			}
			g_context->ClearDepthStencilView(rig.sliceDSV.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
			if (parts.empty()) {
				g_context->OMSetRenderTargets(0, nullptr, rig.sliceDSV.Get());  // bound while the copy is made, as in the game
				g_context->CopySubresourceRegion(rig.slices.Get(), D3D11CalcSubresource(0, Rig::kSlice, 1), 0, 0, 0, rig.kept.Get(), 0, nullptr);
				rig.Draw(all(moving), rig.sliceDSV.Get());
			} else {
				rig.ClearParts(parts);
				std::vector<const Shape*> touching;
				for (const auto& shape : still) {
					const auto rect = rig.RectOf(shape);
					if (std::any_of(parts.begin(), parts.end(), [&rect](const D3D11_RECT& p) { return rect.left < p.right && p.left < rect.right && rect.top < p.bottom && p.top < rect.bottom; }))
						touching.push_back(&shape);
				}
				rig.Draw(touching, rig.keptDSV.Get());
				const std::size_t before = still.size();
				while (still.size() < 120)  // new ones, settled
					still.push_back(MakeShape(rng, a_views));
				std::vector<const Shape*> fresh;
				for (std::size_t i = before; i < still.size(); ++i)
					fresh.push_back(&still[i]);
				rig.Draw(fresh, rig.keptDSV.Get());
				rig.Draw(all(moving), rig.sliceDSV.Get());
				rig.Join();
			}
			g_context->ClearDepthStencilView(rig.wholeDSV.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
			auto everything = all(still);
			for (const auto& shape : moving)
				everything.push_back(&shape);
			std::shuffle(everything.begin(), everything.end(), rng);
			rig.Draw(everything, rig.wholeDSV.Get());
			differing += rig.Read(rig.slices.Get(), Rig::kSlice) != rig.Read(rig.whole.Get(), 0);
		}
		Check(differing == 0, "the light's map equals the one drawn whole");
		std::printf("%d x %d, %d view(s), %d bit: %d frames (%d with changed parts), %d differ\n", a_size, a_size, a_views, a_wide ? 32 : 16, a_frames, changed, differing);

		// The comparison of the self-check.
		g_context->ClearDepthStencilView(rig.wholeDSV.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
		rig.Draw(all(still), rig.wholeDSV.Get());
		Check(rig.Compare()[0] == 0, "the comparison finds nothing in equal maps");
		for (int i = 0; i < 6; ++i) {
			const LONG x = static_cast<LONG>(rng() % static_cast<unsigned>(a_size)), y = static_cast<LONG>(rng() % static_cast<unsigned>(a_size));
			g_context->ClearDepthStencilView(rig.keptDSV.Get(), D3D11_CLEAR_DEPTH, 0.5f, 0);
			g_context->ClearDepthStencilView(rig.wholeDSV.Get(), D3D11_CLEAR_DEPTH, 0.5f, 0);
			rig.ClearParts({ { x, y, x + 1, y + 1 } });
			const auto counts = rig.Compare();
			Check(counts[0] == 1 && counts[1] == static_cast<std::uint32_t>(x + 1) && counts[2] == static_cast<std::uint32_t>(y + 1) && 65535 - counts[3] == static_cast<std::uint32_t>(x) &&
					  65535 - counts[4] == static_cast<std::uint32_t>(y),
				"the comparison finds one texel, in its place");
		}
	}
}

int wmain(int a_count, wchar_t** a_arguments)
{
	const std::wstring folder = a_count > 1 ? a_arguments[1] : L"package\\Shaders";
	Must(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &g_device, nullptr, &g_context), "device");
	Run(folder, 1024, 1, false, 150);
	Run(folder, 1024, 2, false, 150);
	Run(folder, 1024, 2, true, 60);
	Run(folder, 4096, 1, false, 30);
	Run(folder, 4096, 2, false, 30);
	std::printf(g_failures ? "%d FAILED\n" : "all passed\n", g_failures);
	return g_failures ? 1 : 0;
}
