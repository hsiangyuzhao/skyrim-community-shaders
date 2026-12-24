#pragma once

#include "Utils/LightShadowRecord.h"

#include <d3d11.h>
#include <winrt/base.h>

#include <algorithm>
#include <array>
#include <memory>
#include <optional>

namespace LightShadow
{
	/**
	 * @brief The kept maps on the GPU: making, clearing, copying and joining them, sending draws to them, and the self-check's counting.
	 *
	 * Every call but SendDraw, which binds the target of the draw that comes, leaves the pipeline as it found it. No engine headers:
	 * tools/light_shadow_gpu_test.cpp runs this file.
	 */
	class MapGpu
	{
	public:
		struct Map
		{
			winrt::com_ptr<ID3D11Texture2D> texture;
			winrt::com_ptr<ID3D11DepthStencilView> target;
			winrt::com_ptr<ID3D11ShaderResourceView> view;
		};
		struct Counts
		{
			std::uint32_t differ = 0;    ///< texels in which the kept map and its objects drawn again are not the same
			Rect where;
			std::uint32_t drawn = 0;     ///< texels in which the objects drawn again left anything
			std::uint32_t inSlice = 0;   ///< texels of the light's map of a frame that do not follow from the kept map
		};
		/// Two independent countings: the self-check's round, and the joins between them.
		enum Counting : std::uint8_t
		{
			kRound,
			kJoins,
			kCountings
		};
		static constexpr std::uint32_t kTile = 1024;  ///< texels a dispatch goes over, each way

		/// The shaders of LightShadowCache.hlsl and LightShadowCacheCS.hlsl. False: something could not be made.
		bool SetUp(ID3D11Device* a_device, ID3D11DeviceContext* a_context, winrt::com_ptr<ID3D11VertexShader> a_cover, winrt::com_ptr<ID3D11PixelShader> a_join,
			winrt::com_ptr<ID3D11ComputeShader> a_count)
		{
			device = a_device;
			context = a_context;
			coverVS = std::move(a_cover);
			joinPS = std::move(a_join);
			countCS = std::move(a_count);
			CD3D11_DEPTH_STENCIL_DESC depth(D3D11_DEFAULT);
			depth.DepthFunc = D3D11_COMPARISON_ALWAYS;
			bool made = SUCCEEDED(device->CreateDepthStencilState(&depth, always.put()));
			depth.DepthFunc = D3D11_COMPARISON_LESS;
			made = made && SUCCEEDED(device->CreateDepthStencilState(&depth, nearer.put()));
			CD3D11_RASTERIZER_DESC raster(D3D11_DEFAULT);
			raster.CullMode = D3D11_CULL_NONE;
			made = made && SUCCEEDED(device->CreateRasterizerState(&raster, noScissor.put()));
			raster.ScissorEnable = TRUE;
			made = made && SUCCEEDED(device->CreateRasterizerState(&raster, scissor.put()));
			ready = made && coverVS && joinPS && countCS;
			return ready;
		}
		[[nodiscard]] bool Ready() const { return ready; }

		/// The engine's array of light shadow maps and a target view of each slice, as they are now.
		void SetEngine(ID3D11Texture2D* a_maps, ID3D11DepthStencilView* const* a_slices, std::size_t a_count)
		{
			if (a_maps != maps.get()) {
				maps.copy_from(a_maps);  // held: no other texture can come to its address
				desc = {};
				if (maps)
					maps->GetDesc(&desc);
				for (auto& view : sliceViews)
					view = nullptr;
			}
			sliceTargets.fill(nullptr);
			std::copy_n(a_slices, std::min(a_count, sliceTargets.size()), sliceTargets.begin());
		}
		[[nodiscard]] int Width() const { return static_cast<int>(desc.Width); }
		[[nodiscard]] int Height() const { return static_cast<int>(desc.Height); }
		[[nodiscard]] bool HasSlice(std::uint32_t a_slice) const { return a_slice < sliceTargets.size() && a_slice < desc.ArraySize && sliceTargets[a_slice]; }

		std::unique_ptr<Map> Make()
		{
			DXGI_FORMAT target, view;
			if (!maps || !Formats(target, view) || desc.SampleDesc.Count != 1 || desc.MipLevels != 1)
				return nullptr;
			D3D11_TEXTURE2D_DESC own = desc;
			own.ArraySize = 1;
			own.Usage = D3D11_USAGE_DEFAULT;
			own.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
			own.CPUAccessFlags = own.MiscFlags = 0;
			auto map = std::make_unique<Map>();
			const CD3D11_DEPTH_STENCIL_VIEW_DESC targetDesc(D3D11_DSV_DIMENSION_TEXTURE2D, target);
			const CD3D11_SHADER_RESOURCE_VIEW_DESC viewDesc(D3D11_SRV_DIMENSION_TEXTURE2D, view, 0, 1);
			if (FAILED(device->CreateTexture2D(&own, nullptr, map->texture.put())) || FAILED(device->CreateDepthStencilView(map->texture.get(), &targetDesc, map->target.put())) ||
				FAILED(device->CreateShaderResourceView(map->texture.get(), &viewDesc, map->view.put())))
				return nullptr;
			return map;
		}
		/// The map is of the size and format of the engine's.
		[[nodiscard]] bool Fits(const Map& a_map) const
		{
			D3D11_TEXTURE2D_DESC own{};
			a_map.texture->GetDesc(&own);
			return own.Width == desc.Width && own.Height == desc.Height && own.Format == desc.Format;
		}
		[[nodiscard]] std::uint64_t BytesPerMap() const { return static_cast<std::uint64_t>(desc.Width) * desc.Height * (desc.Format == DXGI_FORMAT_R16_TYPELESS ? 2 : 4); }

		void Clear(const Map& a_map) { context->ClearDepthStencilView(a_map.target.get(), D3D11_CLEAR_DEPTH, 1.0f, 0); }
		void ClearParts(const Map& a_map, std::span<const Rect> a_parts)
		{
			Pipeline pipeline(*this);
			const D3D11_VIEWPORT viewport{ 0.0f, 0.0f, static_cast<float>(Width()), static_cast<float>(Height()), 0.0f, 1.0f };
			context->PSSetShader(nullptr, nullptr, 0);
			context->OMSetRenderTargets(0, nullptr, a_map.target.get());
			context->OMSetDepthStencilState(always.get(), 0);
			context->RSSetState(scissor.get());
			context->RSSetViewports(1, &viewport);
			for (const auto& part : a_parts) {
				const D3D11_RECT rect{ part.x0, part.y0, part.x1, part.y1 };
				context->RSSetScissorRects(1, &rect);
				context->Draw(3, 0);
			}
		}
		void CopyToSlice(const Map& a_map, std::uint32_t a_slice)
		{
			context->CopySubresourceRegion(maps.get(), D3D11CalcSubresource(0, a_slice, 1), 0, 0, 0, a_map.texture.get(), 0, nullptr);
		}
		/// The nearer of the kept map and the light's map, into the latter, inside a viewport (x, y, width, height).
		void Join(const Map& a_map, std::uint32_t a_slice, const float (&a_viewport)[4])
		{
			Pipeline pipeline(*this);
			ID3D11ShaderResourceView* const view = a_map.view.get();
			const D3D11_VIEWPORT viewport{ a_viewport[0], a_viewport[1], a_viewport[2], a_viewport[3], 0.0f, 1.0f };
			context->RSSetViewports(1, &viewport);
			context->OMSetRenderTargets(0, nullptr, sliceTargets[a_slice]);
			context->PSSetShaderResources(0, 1, &view);
			context->PSSetShader(joinPS.get(), nullptr, 0);
			context->OMSetDepthStencilState(nearer.get(), 0);
			context->RSSetState(noScissor.get());
			context->Draw(3, 0);
		}

		// ---- the light's draws ---------------------------------------------------------------------------------------------------------------

		/// The draw that comes goes to a map of ours, or (null) to where the engine sends it. The engine binds its target lazily, so what is
		/// bound is asked for at every draw.
		void SendDraw(const Map* a_map)
		{
			winrt::com_ptr<ID3D11DepthStencilView> bound;
			context->OMGetRenderTargets(0, nullptr, bound.put());
			const bool ours = bound && bound == sent;
			if (!a_map) {
				if (ours)
					context->OMSetRenderTargets(0, nullptr, engineTarget.get());
				return;
			}
			if (!ours)
				engineTarget = bound;
			if (bound != a_map->target)
				context->OMSetRenderTargets(0, nullptr, a_map->target.get());
			sent = a_map->target;
		}
		/// After the last draw: what the engine had bound is bound again.
		void EndDraws()
		{
			if (sent)
				SendDraw(nullptr);
			sent = engineTarget = nullptr;
		}

		// ---- counting --------------------------------------------------------------------------------------------------------------------------

		[[nodiscard]] std::uint32_t Tiles() const { return Across() * Down(); }
		bool BeginCount(Counting a_which)
		{
			auto& counter = counters[a_which];
			if (!tileCB) {
				const CD3D11_BUFFER_DESC tile(32, D3D11_BIND_CONSTANT_BUFFER);
				if (FAILED(device->CreateBuffer(&tile, nullptr, tileCB.put())))
					return false;
			}
			if (!counter.view) {
				const CD3D11_BUFFER_DESC counts(32, D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS);
				const CD3D11_BUFFER_DESC readBack(32, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
				const CD3D11_UNORDERED_ACCESS_VIEW_DESC view(D3D11_UAV_DIMENSION_BUFFER, DXGI_FORMAT_R32_TYPELESS, 0, 8, 0, D3D11_BUFFER_UAV_FLAG_RAW);
				counter.counts = counter.readBack = nullptr;
				if (FAILED(device->CreateBuffer(&counts, nullptr, counter.counts.put())) || FAILED(device->CreateBuffer(&readBack, nullptr, counter.readBack.put())) ||
					FAILED(device->CreateUnorderedAccessView(counter.counts.get(), &view, counter.view.put())))
					return false;
			}
			const UINT zero[4]{};
			context->ClearUnorderedAccessViewUint(counter.view.get(), zero);
			return true;
		}
		/// A tile of a kept map against the same objects drawn again.
		void CountMaps(Counting a_which, const Map& a_kept, const Map& a_redrawn, std::uint32_t a_tile) { Dispatch(a_which, 0, a_tile, a_kept, a_redrawn.view.get(), nullptr); }
		/// A tile of the light's map of this frame: just copied from the kept map, or just joined by it.
		void CountSlice(Counting a_which, const Map& a_kept, std::uint32_t a_slice, bool a_joined, std::uint32_t a_tile)
		{
			auto& view = sliceViews[a_slice];
			if (!view) {
				DXGI_FORMAT target, read;
				if (!Formats(target, read))
					return;
				const CD3D11_SHADER_RESOURCE_VIEW_DESC viewDesc(D3D11_SRV_DIMENSION_TEXTURE2DARRAY, read, 0, 1, a_slice, 1);
				if (FAILED(device->CreateShaderResourceView(maps.get(), &viewDesc, view.put())))
					return;
			}
			// A texture that is a target cannot be read.
			ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
			winrt::com_ptr<ID3D11DepthStencilView> target;
			context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets, target.put());
			context->OMSetRenderTargets(0, nullptr, nullptr);
			Dispatch(a_which, a_joined ? 2 : 1, a_tile, a_kept, nullptr, view.get());
			context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets, target.get());
			for (auto* bound : targets)
				if (bound)
					bound->Release();
		}
		void EndCount(Counting a_which) { context->CopyResource(counters[a_which].readBack.get(), counters[a_which].counts.get()); }
		/// False: not there yet. No counts: they were lost.
		bool ReadCount(Counting a_which, std::optional<Counts>& o_counts)
		{
			o_counts.reset();
			D3D11_MAPPED_SUBRESOURCE mapped{};
			const HRESULT result = context->Map(counters[a_which].readBack.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
			if (result == DXGI_ERROR_WAS_STILL_DRAWING)
				return false;
			if (FAILED(result))
				return true;
			std::uint32_t n[7];
			std::memcpy(n, mapped.pData, sizeof(n));
			context->Unmap(counters[a_which].readBack.get(), 0);
			o_counts = Counts{ n[0], n[0] ? Rect{ static_cast<int>(65535 - n[3]), static_cast<int>(65535 - n[4]), static_cast<int>(n[1]), static_cast<int>(n[2]) } : Rect{}, n[5], n[6] };
			return true;
		}

	private:
		/// Formats whose values pass through the pixel shader unchanged.
		bool Formats(DXGI_FORMAT& o_target, DXGI_FORMAT& o_view) const
		{
			switch (desc.Format) {
			case DXGI_FORMAT_R16_TYPELESS:
				o_target = DXGI_FORMAT_D16_UNORM, o_view = DXGI_FORMAT_R16_UNORM;
				return true;
			case DXGI_FORMAT_R32_TYPELESS:
				o_target = DXGI_FORMAT_D32_FLOAT, o_view = DXGI_FORMAT_R32_FLOAT;
				return true;
			default:
				return false;
			}
		}
		[[nodiscard]] std::uint32_t Across() const { return (desc.Width + kTile - 1) / kTile; }
		[[nodiscard]] std::uint32_t Down() const { return (desc.Height + kTile - 1) / kTile; }
		void Dispatch(Counting a_which, std::uint32_t a_mode, std::uint32_t a_tile, const Map& a_kept, ID3D11ShaderResourceView* a_redrawn, ID3D11ShaderResourceView* a_slice)
		{
			const std::uint32_t tile[8] = { a_tile % Across() * kTile, a_tile / Across() * kTile, desc.Width, desc.Height, a_mode, 0, 0, 0 };
			context->UpdateSubresource(tileCB.get(), 0, nullptr, tile, 0, 0);
			winrt::com_ptr<ID3D11ComputeShader> cs;
			winrt::com_ptr<ID3D11Buffer> cb;
			winrt::com_ptr<ID3D11UnorderedAccessView> uav;
			ID3D11ShaderResourceView* views[3]{};
			context->CSGetShader(cs.put(), nullptr, nullptr);
			context->CSGetConstantBuffers(0, 1, cb.put());
			context->CSGetUnorderedAccessViews(0, 1, uav.put());
			context->CSGetShaderResources(0, 3, views);
			ID3D11ShaderResourceView* const read[3] = { a_kept.view.get(), a_redrawn, a_slice };
			ID3D11UnorderedAccessView* const counts = counters[a_which].view.get();
			ID3D11Buffer* const constants = tileCB.get();
			context->CSSetShader(countCS.get(), nullptr, 0);
			context->CSSetShaderResources(0, 3, read);
			context->CSSetUnorderedAccessViews(0, 1, &counts, nullptr);
			context->CSSetConstantBuffers(0, 1, &constants);
			context->Dispatch(kTile / 8, kTile / 8, 1);
			ID3D11Buffer* const oldCB = cb.get();
			ID3D11UnorderedAccessView* const oldUav = uav.get();
			context->CSSetShader(cs.get(), nullptr, 0);
			context->CSSetShaderResources(0, 3, views);
			context->CSSetUnorderedAccessViews(0, 1, &oldUav, nullptr);
			context->CSSetConstantBuffers(0, 1, &oldCB);
			for (auto* view : views)
				if (view)
					view->Release();
		}

		/// The parts of the pipeline a draw here uses, put back as they were.
		class Pipeline
		{
		public:
			explicit Pipeline(MapGpu& a_gpu) :
				context(a_gpu.context)
			{
				context->IAGetInputLayout(layout.put());
				context->IAGetPrimitiveTopology(&topology);
				context->VSGetShader(vs.put(), nullptr, nullptr);
				context->PSGetShader(ps.put(), nullptr, nullptr);
				context->PSGetShaderResources(0, 1, texture.put());
				context->RSGetState(raster.put());
				context->RSGetScissorRects(&scissorCount, scissors);
				context->RSGetViewports(&viewportCount, viewports);
				context->OMGetDepthStencilState(depth.put(), &stencilRef);
				context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets, target.put());
				context->IASetInputLayout(nullptr);
				context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
				context->VSSetShader(a_gpu.coverVS.get(), nullptr, 0);
			}
			~Pipeline()
			{
				context->IASetInputLayout(layout.get());
				context->IASetPrimitiveTopology(topology);
				context->VSSetShader(vs.get(), nullptr, 0);
				context->PSSetShader(ps.get(), nullptr, 0);
				ID3D11ShaderResourceView* const none = nullptr;
				context->PSSetShaderResources(0, 1, &none);
				context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets, target.get());
				ID3D11ShaderResourceView* const before = texture.get();
				context->PSSetShaderResources(0, 1, &before);
				context->RSSetState(raster.get());
				context->RSSetScissorRects(scissorCount, scissors);
				context->RSSetViewports(viewportCount, viewports);
				context->OMSetDepthStencilState(depth.get(), stencilRef);
				for (auto* view : targets)
					if (view)
						view->Release();
			}
			Pipeline(const Pipeline&) = delete;
			Pipeline& operator=(const Pipeline&) = delete;

		private:
			static constexpr UINT kMost = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
			ID3D11DeviceContext* context;
			winrt::com_ptr<ID3D11InputLayout> layout;
			D3D11_PRIMITIVE_TOPOLOGY topology{};
			winrt::com_ptr<ID3D11VertexShader> vs;
			winrt::com_ptr<ID3D11PixelShader> ps;
			winrt::com_ptr<ID3D11ShaderResourceView> texture;
			winrt::com_ptr<ID3D11RasterizerState> raster;
			UINT scissorCount = kMost, viewportCount = kMost;
			D3D11_RECT scissors[kMost]{};
			D3D11_VIEWPORT viewports[kMost]{};
			winrt::com_ptr<ID3D11DepthStencilState> depth;
			UINT stencilRef = 0;
			ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
			winrt::com_ptr<ID3D11DepthStencilView> target;
		};

		struct Counter
		{
			winrt::com_ptr<ID3D11Buffer> counts, readBack;
			winrt::com_ptr<ID3D11UnorderedAccessView> view;
		};

		ID3D11Device* device = nullptr;
		ID3D11DeviceContext* context = nullptr;
		bool ready = false;
		winrt::com_ptr<ID3D11VertexShader> coverVS;
		winrt::com_ptr<ID3D11PixelShader> joinPS;
		winrt::com_ptr<ID3D11ComputeShader> countCS;
		winrt::com_ptr<ID3D11DepthStencilState> always, nearer;
		winrt::com_ptr<ID3D11RasterizerState> scissor, noScissor;
		winrt::com_ptr<ID3D11Buffer> tileCB;
		std::array<Counter, kCountings> counters;

		winrt::com_ptr<ID3D11Texture2D> maps;  // the engine's
		D3D11_TEXTURE2D_DESC desc{};
		std::array<ID3D11DepthStencilView*, 8> sliceTargets{};
		std::array<winrt::com_ptr<ID3D11ShaderResourceView>, 8> sliceViews;
		winrt::com_ptr<ID3D11DepthStencilView> engineTarget, sent;
	};
}
