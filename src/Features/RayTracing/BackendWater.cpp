// (R8, specs\spec-r6-r8.md 4.3) "New Rules: Water This Frame", the Backend's part: the water surface texture (D3D11 draws this frame's water
// distance into it before the ready signal) and the water's own lights texture (TraceFogCS FOG_WATER writes it in the fog list, the Water shader
// reads it in the same frame behind the fog fence). Both at the render size, one set each, made outside any command list.
#include "Backend.h"

namespace RayTracingRT
{
	bool Backend::WaterOwnReady(std::uint32_t a_width, std::uint32_t a_height) const
	{
		if (!waterSurface_.resource11 || !waterOwn_.resource12)
			return false;
		D3D11_TEXTURE2D_DESC d{};
		waterSurface_.resource11->GetDesc(&d);
		return d.Width == a_width && d.Height == a_height;
	}

	bool Backend::EnsureWaterOwnTextures(std::uint32_t a_width, std::uint32_t a_height)
	{
		if (!WaterOwnAvailable() || !stagingHeap_ || a_width == 0 || a_height == 0)
			return false;
		if (WaterOwnReady(a_width, a_height))
			return true;
		ReleaseWaterOwnTextures();
		if (!CreateSharedTexture(a_width, a_height, kWaterSurfaceFormat, true, false, waterSurface_, "RayTracing Water Surface (R8)", false) ||
			!CreateSharedTexture(a_width, a_height, kWaterOwnFormat, false, true, waterOwn_, "RayTracing Water Own Lights (R8)", false)) {
			ReleaseWaterOwnTextures();
			logger::warn("[RayTracing] Water This Frame: could not create its textures ({}x{}); the water keeps the old path", a_width, a_height);
			return false;
		}
		WriteWaterOwnDescriptors();
		logger::info("[RayTracing] Water This Frame: textures {}x{}", a_width, a_height);
		return true;
	}

	void Backend::ReleaseWaterOwnTextures()
	{
		// A submission in flight may still read / write them: D3D12 keeps them until it is done (Retire).
		for (auto* tex : { &waterSurface_, &waterOwn_ }) {
			if (tex->resource12)
				Retire(tex->resource12, 0, nullptr);
			*tex = {};
		}
		WriteWaterOwnDescriptors();
	}

	void Backend::WriteWaterOwnDescriptors()
	{
		if (!stagingHeap_ || !device_)
			return;
		D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = kWaterSurfaceFormat;
		srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv.Texture2D.MipLevels = 1;
		D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = kWaterOwnFormat;
		uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		// The fog table of set s starts at kDynFog + 4 s; its water ranges sit 19 / 20 slots further (CreateFogPipeline).
		for (std::uint32_t set = 0; set < 2; ++set) {
			const std::uint32_t base = kDynFogWater + set * 4;
			device_->CreateShaderResourceView(waterSurface_.resource12.Get(), &srv, StagingCpu(base));
			device_->CreateUnorderedAccessView(waterOwn_.resource12.Get(), nullptr, &uav, StagingCpu(base + 1));
		}
	}
}
