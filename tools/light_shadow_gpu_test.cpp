// src/Utils/LightShadowGpu.h (what LightShadowCache does on the GPU) on this machine's device, with the shader files the plugin compiles: is the
// light's map the same, bit by bit, as when everything is drawn into it?
//   quiet frames   clear the slice, copy the kept map over it, draw what moves
//   changed frames clear the changed parts of the kept map, draw into it what touches them, draw what moves into the slice, join the two
//   both for one view (spot) and two (omni: upper and lower half), 16 bit and 32 bit depth, with the game's kind of depth bias
// Still and moving draws come mixed and are sent to their maps one by one, as in the game; the pipeline is left as it was found. And the
// self-check's counting finds a planted difference, and only that, in the right place, in the kept map and in the slice.
// Build (x64 Native Tools prompt, in the repo): cl /std:c++20 /EHsc /O2 /W4 /WX /nologo /I src tools\light_shadow_gpu_test.cpp && light_shadow_gpu_test.exe package\Shaders
#define NOMINMAX
#include "Utils/LightShadowGpu.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <random>
#include <string>
#include <vector>

#pragma comment(lib, "d3d11")
#pragma comment(lib, "d3dcompiler")

using Microsoft::WRL::ComPtr;
using namespace LightShadow;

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
		DXGI_FORMAT resource, target;
		MapGpu gpu;
		std::unique_ptr<MapGpu::Map> kept, redrawn;
		ComPtr<ID3D11Texture2D> slices, whole, staging;
		ComPtr<ID3D11DepthStencilView> sliceDSVs[4], wholeDSV;
		ComPtr<ID3D11VertexShader> shapeVS;
		ComPtr<ID3D11InputLayout> layout;
		ComPtr<ID3D11DepthStencilState> lessEqual;
		ComPtr<ID3D11RasterizerState> bias;
		ComPtr<ID3D11Buffer> vertices;

		Rig(const std::wstring& a_folder, int a_size, int a_views, bool a_wide) :
			size(a_size), views(a_views), resource(a_wide ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_R16_TYPELESS), target(a_wide ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_D16_UNORM)
		{
			CD3D11_TEXTURE2D_DESC desc(resource, size, size, 4, 1, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
			Must(g_device->CreateTexture2D(&desc, nullptr, &slices), "slices");
			desc.ArraySize = 1;
			Must(g_device->CreateTexture2D(&desc, nullptr, &whole), "whole");
			CD3D11_TEXTURE2D_DESC stagingDesc(resource, size, size, 1, 1, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
			Must(g_device->CreateTexture2D(&stagingDesc, nullptr, &staging), "staging");
			ID3D11DepthStencilView* targets[4];
			for (UINT i = 0; i < 4; ++i) {
				const CD3D11_DEPTH_STENCIL_VIEW_DESC sliceDesc(D3D11_DSV_DIMENSION_TEXTURE2DARRAY, target, 0, i, 1);
				Must(g_device->CreateDepthStencilView(slices.Get(), &sliceDesc, &sliceDSVs[i]), "slice view");
				targets[i] = sliceDSVs[i].Get();
			}
			const CD3D11_DEPTH_STENCIL_VIEW_DESC oneDesc(D3D11_DSV_DIMENSION_TEXTURE2D, target);
			Must(g_device->CreateDepthStencilView(whole.Get(), &oneDesc, &wholeDSV), "whole view");

			ComPtr<ID3DBlob> code, errors;
			Must(D3DCompile(kShapeVS, std::strlen(kShapeVS), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &code, &errors), "shape shader");
			Must(g_device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shapeVS), "shape shader");
			const D3D11_INPUT_ELEMENT_DESC element{ "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 };
			Must(g_device->CreateInputLayout(&element, 1, code->GetBufferPointer(), code->GetBufferSize(), &layout), "layout");
			winrt::com_ptr<ID3D11VertexShader> cover;
			winrt::com_ptr<ID3D11PixelShader> join;
			winrt::com_ptr<ID3D11ComputeShader> count;
			code = Compile(a_folder + L"\\LightShadowCache.hlsl", "VSHADER", "vs_5_0");
			Must(g_device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, cover.put()), "cover shader");
			code = Compile(a_folder + L"\\LightShadowCache.hlsl", "PSHADER", "ps_5_0");
			Must(g_device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, join.put()), "join shader");
			code = Compile(a_folder + L"\\LightShadowCacheCS.hlsl", "COMPUTESHADER", "cs_5_0");
			Must(g_device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, count.put()), "count shader");
			Check(gpu.SetUp(g_device.Get(), g_context.Get(), std::move(cover), std::move(join), std::move(count)) && gpu.Ready(), "set up");
			gpu.SetEngine(slices.Get(), targets, 4);
			kept = gpu.Make();
			redrawn = gpu.Make();
			Check(kept && redrawn && gpu.Fits(*kept) && gpu.HasSlice(3) && !gpu.HasSlice(4) && gpu.Width() == size, "maps are made");

			CD3D11_DEPTH_STENCIL_DESC depth(D3D11_DEFAULT);
			depth.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
			Must(g_device->CreateDepthStencilState(&depth, &lessEqual), "state");
			CD3D11_RASTERIZER_DESC raster(D3D11_DEFAULT);
			raster.CullMode = D3D11_CULL_NONE;
			raster.DepthBias = 40;
			raster.SlopeScaledDepthBias = 2.5f;
			Must(g_device->CreateRasterizerState(&raster, &bias), "state");

			const CD3D11_BUFFER_DESC vertexDesc(1 << 20, D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
			Must(g_device->CreateBuffer(&vertexDesc, nullptr, &vertices), "vertices");
		}

		D3D11_VIEWPORT Viewport(std::uint32_t a_view) const
		{
			const float height = static_cast<float>(size) / static_cast<float>(views);
			return { 0.0f, height * static_cast<float>(a_view), static_cast<float>(size), height, 0.0f, 1.0f };
		}
		Rect RectOf(const Shape& a_shape) const
		{
			const auto vp = Viewport(a_shape.view);
			const auto x = [&vp](float v) { return vp.TopLeftX + (v * 0.5f + 0.5f) * vp.Width; };
			const auto y = [&vp](float v) { return vp.TopLeftY + (0.5f - v * 0.5f) * vp.Height; };
			const auto clampX = [&](float v) { return static_cast<int>(std::clamp(v, 0.0f, vp.Width)); };
			const auto clampY = [&](float v) { return static_cast<int>(std::clamp(v, vp.TopLeftY, vp.TopLeftY + vp.Height)); };
			return { clampX(x(a_shape.x - a_shape.size) - 2), clampY(y(a_shape.y + a_shape.size) - 2), clampX(x(a_shape.x + a_shape.size) + 3), clampY(y(a_shape.y - a_shape.size) + 3) };
		}
		/// a_sorted: called before each draw, as the plugin is.
		void Draw(const std::vector<const Shape*>& a_shapes, ID3D11DepthStencilView* a_target, const std::function<void(const Shape*)>& a_sorted = {})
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
				if (a_sorted)
					a_sorted(shape);
				g_context->Draw(static_cast<UINT>(shape->triangles.size()), 0);
			}
		}
		/// What is bound, for the check that every call leaves it as it was.
		static std::vector<const void*> Bound()
		{
			ComPtr<ID3D11InputLayout> inputs;
			ComPtr<ID3D11VertexShader> vs;
			ComPtr<ID3D11PixelShader> ps;
			ComPtr<ID3D11ComputeShader> cs;
			ComPtr<ID3D11DepthStencilView> target;
			ComPtr<ID3D11DepthStencilState> depth;
			ComPtr<ID3D11RasterizerState> raster;
			ComPtr<ID3D11ShaderResourceView> texture;
			UINT reference, count = 1;
			D3D11_VIEWPORT viewport{};
			g_context->IAGetInputLayout(&inputs);
			g_context->VSGetShader(&vs, nullptr, nullptr);
			g_context->PSGetShader(&ps, nullptr, nullptr);
			g_context->CSGetShader(&cs, nullptr, nullptr);
			g_context->OMGetRenderTargets(0, nullptr, &target);
			g_context->OMGetDepthStencilState(&depth, &reference);
			g_context->RSGetState(&raster);
			g_context->PSGetShaderResources(0, 1, &texture);
			g_context->RSGetViewports(&count, &viewport);
			return { inputs.Get(), vs.Get(), ps.Get(), cs.Get(), target.Get(), depth.Get(), raster.Get(), texture.Get(), reinterpret_cast<const void*>(static_cast<std::uintptr_t>(viewport.TopLeftY * 65536.0f + viewport.Height)) };
		}
		template <class Call>
		void Leaves(const Call& a_call, const char* a_what)
		{
			const auto before = Bound();
			a_call();
			Check(Bound() == before, a_what);
		}
		void Join(UINT a_slice)
		{
			for (int i = 0; i < views; ++i) {
				const auto v = Viewport(static_cast<std::uint32_t>(i));
				Leaves([&] { gpu.Join(*kept, a_slice, { v.TopLeftX, v.TopLeftY, v.Width, v.Height }); }, "a join leaves the pipeline as it was");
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
		/// Kept against redrawn, or against a slice, as the self-check counts them: tile by tile.
		MapGpu::Counts Count(bool a_slice, bool a_joined, UINT a_which)
		{
			Check(gpu.BeginCount(MapGpu::kRound), "count");
			g_context->OMSetRenderTargets(0, nullptr, sliceDSVs[a_which].Get());  // bound, as in the game
			Leaves([&] {
				for (std::uint32_t tile = 0; tile < gpu.Tiles(); ++tile)
					a_slice ? gpu.CountSlice(MapGpu::kRound, *kept, a_which, a_joined, tile) : gpu.CountMaps(MapGpu::kRound, *kept, *redrawn, tile);
			}, "counting leaves the pipeline as it was");
			gpu.EndCount(MapGpu::kRound);
			std::optional<MapGpu::Counts> counts;
			while (!gpu.ReadCount(MapGpu::kRound, counts))
				Sleep(0);
			Check(counts.has_value(), "counts are read");
			return counts.value_or(MapGpu::Counts{});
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
		still.reserve(200);  // pointers into it stay good
		for (int i = 0; i < 120; ++i)
			still.push_back(MakeShape(rng, a_views));
		const auto all = [](const std::vector<Shape>& a_shapes) {
			std::vector<const Shape*> list;
			for (const auto& shape : a_shapes)
				list.push_back(&shape);
			return list;
		};
		rig.gpu.Clear(*rig.kept);
		rig.Draw(all(still), rig.kept->target.get());
		int differing = 0, changed = 0;
		for (int frame = 0; frame < a_frames; ++frame) {
			moving.clear();
			for (unsigned i = rng() % 12; i > 0; --i)
				moving.push_back(MakeShape(rng, a_views));
			std::vector<Rect> parts;
			if (frame % 3) {
				for (unsigned i = 1 + rng() % 4; i > 0; --i) {
					const std::size_t which = rng() % still.size();
					parts.push_back(rig.RectOf(still[which]));  // gone from the kept map
					still.erase(still.begin() + static_cast<std::ptrdiff_t>(which));
				}
				++changed;
			}
			const UINT slice = static_cast<UINT>(frame) % 4;
			g_context->ClearDepthStencilView(rig.sliceDSVs[slice].Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
			g_context->OMSetRenderTargets(0, nullptr, rig.sliceDSVs[slice].Get());  // bound by the engine
			if (parts.empty()) {
				rig.Leaves([&] { rig.gpu.CopyToSlice(*rig.kept, slice); }, "a copy leaves the pipeline as it was");
				rig.Draw(all(moving), rig.sliceDSVs[slice].Get());
			} else {
				rig.Leaves([&] { rig.gpu.ClearParts(*rig.kept, parts); }, "clearing leaves the pipeline as it was");
				std::vector<const Shape*> toKept, mixed;
				for (const auto& shape : still) {
					const auto rect = rig.RectOf(shape);
					if (std::any_of(parts.begin(), parts.end(), [&rect](const Rect& p) { return p.Overlaps(rect); }))
						toKept.push_back(&shape);
				}
				const std::size_t before = still.size();
				while (still.size() < 120)  // new ones, settled
					still.push_back(MakeShape(rng, a_views));
				for (std::size_t i = before; i < still.size(); ++i)
					toKept.push_back(&still[i]);
				mixed = toKept;
				for (const auto& shape : moving)
					mixed.push_back(&shape);
				std::shuffle(mixed.begin(), mixed.end(), rng);
				rig.Draw(mixed, rig.sliceDSVs[slice].Get(), [&](const Shape* a_shape) { rig.gpu.SendDraw(std::find(toKept.begin(), toKept.end(), a_shape) != toKept.end() ? rig.kept.get() : nullptr); });
				rig.gpu.EndDraws();
				ComPtr<ID3D11DepthStencilView> bound;
				g_context->OMGetRenderTargets(0, nullptr, &bound);
				Check(bound == rig.sliceDSVs[slice], "after the draws the engine's target is bound");
				rig.Join(slice);
				Check(rig.Count(true, true, slice).inSlice == 0, "nothing in the joined map is farther than in the kept one");
			}
			g_context->ClearDepthStencilView(rig.wholeDSV.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0);
			auto everything = all(still);
			for (const auto& shape : moving)
				everything.push_back(&shape);
			std::shuffle(everything.begin(), everything.end(), rng);
			rig.Draw(everything, rig.wholeDSV.Get());
			differing += rig.Read(rig.slices.Get(), slice) != rig.Read(rig.whole.Get(), 0);
		}
		Check(differing == 0, "the light's map equals the one drawn whole");
		std::printf("%d x %d, %d view(s), %d bit: %d frames (%d with changed parts), %d differ\n", a_size, a_size, a_views, a_wide ? 32 : 16, a_frames, changed, differing);

		// The counting of the self-check.
		rig.gpu.Clear(*rig.redrawn);
		rig.Draw(all(still), rig.redrawn->target.get());
		const auto same = rig.Count(false, false, 0);
		Check(same.differ == 0 && same.drawn > 0, "equal maps, and not empty ones");
		for (int i = 0; i < 6; ++i) {
			const int x = static_cast<int>(rng() % static_cast<unsigned>(a_size)), y = static_cast<int>(rng() % static_cast<unsigned>(a_size));
			g_context->ClearDepthStencilView(rig.kept->target.get(), D3D11_CLEAR_DEPTH, 0.5f, 0);
			rig.gpu.Clear(*rig.redrawn);
			Check(rig.Count(false, false, 0).drawn == 0, "an empty map is seen to be empty");
			g_context->ClearDepthStencilView(rig.redrawn->target.get(), D3D11_CLEAR_DEPTH, 0.5f, 0);
			const UINT slice = rng() % 4;
			g_context->ClearDepthStencilView(rig.sliceDSVs[slice].Get(), D3D11_CLEAR_DEPTH, 0.5f, 0);
			const Rect one{ x, y, x + 1, y + 1 };
			rig.gpu.ClearParts(*rig.redrawn, std::span(&one, 1));
			const auto counts = rig.Count(false, false, 0);
			Check(counts.differ == 1 && counts.where.x0 == x && counts.where.y0 == y && counts.where.x1 == x + 1 && counts.where.y1 == y + 1, "one texel is found, in its place");
			Check(rig.Count(true, false, slice).inSlice == 0, "a slice like the kept map");
			rig.gpu.ClearParts(*rig.kept, std::span(&one, 1));
			Check(rig.Count(true, false, slice).inSlice == 1 && rig.Count(true, true, slice).inSlice == 0, "one texel nearer: wrong after a copy, right after a join");
			g_context->ClearDepthStencilView(rig.sliceDSVs[slice].Get(), D3D11_CLEAR_DEPTH, 0.75f, 0);
			Check(rig.Count(true, true, slice).inSlice == static_cast<std::uint32_t>(a_size * a_size - 1), "farther than the kept map: wrong after a join");
			Check(rig.Count(true, false, (slice + 1) % 4).inSlice != 0, "another slice is another slice");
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
