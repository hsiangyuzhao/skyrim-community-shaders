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
			// (R8 telemetry) The counters (u4, raw; a null view without them: the R8 kernels then count into nothing).
			D3D12_UNORDERED_ACCESS_VIEW_DESC raw{};
			raw.Format = DXGI_FORMAT_R32_TYPELESS;
			raw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
			raw.Buffer.NumElements = kFogCountWords;
			raw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
			device_->CreateUnorderedAccessView(fogCounter_.Get(), nullptr, &raw, StagingCpu(kDynFogCount + set * 4));
		}
	}

	void Backend::CreateFogCounter()
	{
		// (R8 telemetry) Made once with the Backend (outside any list); a failure only leaves the counts at -1.
		if (fogCounter_ || !device_)
			return;
		fogCounter_ = CreateBuffer(sizeof(std::uint32_t) * RayCounterWords::kFogCounterWords, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
		fogCounterReadback_ = CreateBuffer(sizeof(std::uint32_t) * kFogCountWords * kContexts, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, false);
		void* mapped = nullptr;
		if (!fogCounter_ || !fogCounterReadback_ || FAILED(fogCounterReadback_->Map(0, nullptr, &mapped)) || !mapped) {
			fogCounter_.Reset();
			fogCounterReadback_.Reset();
			logger::warn("[RayTracing] New Rules (R8): could not create the fog / water counters; fog_ratio_used and water_unanswered stay -1");
			return;
		}
		fogCounterMapped_ = static_cast<const std::uint32_t*>(mapped);
		fogCounterValid_ = false;
	}

	void Backend::ReleaseFogCounter()
	{
		if (fogCounterReadback_ && fogCounterMapped_)
			fogCounterReadback_->Unmap(0, nullptr);
		fogCounterMapped_ = nullptr;
		fogCounter_.Reset();
		fogCounterReadback_.Reset();
		fogCounterValid_ = false;
		for (auto& context : contexts_)
			context.fogCounted = false;
	}

	void Backend::CollectFogCounts(std::size_t a_index)
	{
		// (R8 telemetry) Once per finished submission, oldest first (CollectCompleted): the counters only grow, so this submission's work is the
		// difference to the last read-back, divided by the frames the kernels counted themselves (kFogFrameWord, kWaterFrameWord).
		namespace Rcw = RayCounterWords;
		auto& context = contexts_[a_index];
		if (!context.fogCounted || !fogCounterMapped_) {
			stats_.fogRatioUsed = -1.0f;
			stats_.fogLitCells = stats_.waterLitPixels = stats_.waterUnanswered = stats_.waterUnansweredPixels = -1;
			return;
		}
		context.fogCounted = false;
		std::array<std::uint32_t, kFogCountWords> words{};
		std::copy_n(fogCounterMapped_ + static_cast<std::size_t>(kFogCountWords) * a_index, kFogCountWords, words.begin());
		if (fogCounterValid_) {
			const auto d = [&](std::size_t w) { return static_cast<std::uint32_t>(words[w] - fogCounterPrev_[w]); };
			const std::uint32_t fogFrames = d(Rcw::kFogFrameWord), waterFrames = d(Rcw::kWaterFrameWord);
			if (fogFrames != 0) {
				stats_.fogLitCells = d(Rcw::kFogLitCellWord) / fogFrames;
				stats_.fogRatioUsed = d(Rcw::kFogLitCellWord) != 0 ? static_cast<float>(static_cast<double>(d(Rcw::kFogRestCellWord)) / static_cast<double>(d(Rcw::kFogLitCellWord))) : 0.0f;
			} else {
				stats_.fogRatioUsed = -1.0f;
				stats_.fogLitCells = -1;
			}
			if (waterFrames != 0) {
				stats_.waterLitPixels = d(Rcw::kWaterLitPixelWord) / waterFrames;
				stats_.waterUnanswered = d(Rcw::kWaterUnansweredWord) / waterFrames;
				stats_.waterUnansweredPixels = d(Rcw::kWaterUnansweredPixelWord) / waterFrames;
			} else {
				stats_.waterLitPixels = stats_.waterUnanswered = stats_.waterUnansweredPixels = -1;
			}
			for (std::size_t i = 0; i < Stats::kSegCounters; ++i)  // (U2-3) the fog lamps' / water lamps' ray segment counters, per read-back
				stats_.segPerFrame[Stats::kSegFog][i] = d(Rcw::kFogSegWord + i);
		}
		fogCounterPrev_ = words;
		fogCounterValid_ = true;
	}
}
