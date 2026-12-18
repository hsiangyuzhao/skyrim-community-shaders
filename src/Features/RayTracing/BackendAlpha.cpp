// (45h) Alpha-tested casters on the ray tracer's D3D12 side: the textures their cut-outs come
// from, their texcoords and the per-shape records the alpha variant of TraceShadowsCS reads.
//
// Textures: every cut-out texture gets a 256x256 alpha copy (5 mips) in a texture array shared from
// D3D11, made by AlphaMaskCS on D3D11 before the frame's trace (the D3D12 queue waits for D3D11 on the GPU, so the trace sees it).
// Texcoords: one buffer, a range per alpha BLAS ((47q) 2 uint2 per triangle: uv0, uv1 / uv2, the 3 vertex alphas; PackAlphaCorners).
// Records: a CPU table; each command context keeps its own upload copy, rewritten when the table
// changed, so a record can be reused at once without touching a submission in flight.
// Descriptor slots, copy layers and texcoord ranges are reused only after the GPU passed the
// fence of the last submission that could read them.

#include "Backend.h"
#include "SheetPairing.h"  // (R7) HalfToFloat

#include "Utils/D3D.h"

#include <bit>

#include <dxgi1_2.h>

namespace RayTracingRT
{
	namespace
	{
		std::string Hr(HRESULT a_hr) { return std::format("0x{:08X}", static_cast<std::uint32_t>(a_hr)); }
	}

	bool PackAlphaCorners(std::vector<std::uint32_t>& a_corners, std::uint32_t a_triangles)
	{
		// (47q) Captured as 3 corners per triangle, (half2 texcoord, vertex alpha float bits) each; traced as 2 entries per triangle:
		// (uv0, uv1), (uv2, alpha0 | alpha1 << 8 | alpha2 << 16). Every vertex alpha the captures write is byte / 255 or 1, exact in 8 bits.
		if (a_triangles == 0 || a_corners.size() != static_cast<std::size_t>(a_triangles) * 6)
			return false;
		for (std::size_t t = 0; t < a_triangles; ++t) {
			const std::uint32_t* in = a_corners.data() + t * 6;
			std::uint32_t alphas = 0;
			for (int c = 0; c < 3; ++c) {
				const float a = std::bit_cast<float>(in[c * 2 + 1]);
				const float clamped = std::isfinite(a) ? std::clamp(a, 0.0f, 1.0f) : 1.0f;
				alphas |= static_cast<std::uint32_t>(std::lround(clamped * 255.0f)) << (8 * c);
			}
			const std::uint32_t packed[4] = { in[0], in[2], in[4], alphas };
			std::copy_n(packed, 4, a_corners.data() + t * 4);  // t * 4 + 3 < t * 6 + 4 for t >= 0: never overwrites unread input
		}
		a_corners.resize(static_cast<std::size_t>(a_triangles) * 4);
		return true;
	}

	float MedianTexelDensity(const ChunkGeometry& a_geometry)
	{
		// (R7, spec-r6-r8 3.1) Texcoords per mesh unit of a cut-out mesh: the median over its triangles of sqrt(texcoord area / area), from the
		// corners as captured (3 per triangle: half2 texcoord, vertex alpha). Degenerate triangles are left out; 0 = none measurable.
		const std::size_t triangles = a_geometry.indices.size() / 3;
		if (triangles == 0 || a_geometry.alphaUV.size() != triangles * 6)
			return 0.0f;
		std::vector<float> ratio;
		ratio.reserve(triangles);
		const auto& p = a_geometry.positions;
		for (std::size_t t = 0; t < triangles; ++t) {
			const float* v[3];
			bool ok = true;
			for (int c = 0; c < 3 && ok; ++c) {
				const std::size_t i = static_cast<std::size_t>(a_geometry.indices[t * 3 + c]) * 3;
				ok = i + 2 < p.size();
				v[c] = ok ? p.data() + i : nullptr;
			}
			if (!ok)
				continue;
			double uv[3][2];
			for (int c = 0; c < 3; ++c) {
				const std::uint32_t w = a_geometry.alphaUV[t * 6 + c * 2];
				uv[c][0] = RayTracingSheets::HalfToFloat(w & 0xFFFFu);
				uv[c][1] = RayTracingSheets::HalfToFloat(w >> 16);
			}
			const double ua = 0.5 * std::abs((uv[1][0] - uv[0][0]) * (uv[2][1] - uv[0][1]) - (uv[2][0] - uv[0][0]) * (uv[1][1] - uv[0][1]));
			const double e1[3] = { double(v[1][0]) - v[0][0], double(v[1][1]) - v[0][1], double(v[1][2]) - v[0][2] };
			const double e2[3] = { double(v[2][0]) - v[0][0], double(v[2][1]) - v[0][1], double(v[2][2]) - v[0][2] };
			const double cx = e1[1] * e2[2] - e1[2] * e2[1], cy = e1[2] * e2[0] - e1[0] * e2[2], cz = e1[0] * e2[1] - e1[1] * e2[0];
			const double pa = 0.5 * std::sqrt(cx * cx + cy * cy + cz * cz);
			if (std::isfinite(ua) && std::isfinite(pa) && ua > 0.0 && pa > 1e-6)
				ratio.push_back(static_cast<float>(std::sqrt(ua / pa)));
		}
		if (ratio.empty())
			return 0.0f;
		auto mid = ratio.begin() + ratio.size() / 2;
		std::nth_element(ratio.begin(), mid, ratio.end());
		return *mid;
	}

	void Backend::SetAlphaFault(std::string a_reason)
	{
		if (!alphaFault_.empty())
			return;
		alphaFault_ = std::move(a_reason);
		logger::error("[RayTracing] Alpha-tested casters: {} -- switched off", alphaFault_);
	}

	void Backend::UpdateAlphaTextureStats()
	{
		alphaStats_.texturesFallback = alphaStats_.texturesPending = 0;
		for (const auto& entry : alphaTextures_) {
			if (!entry.live)
				continue;
			++alphaStats_.texturesFallback;
			if (!entry.ready)
				++alphaStats_.texturesPending;
		}
	}

	// ---------------------------------------------------------------------------------------------
	// Texcoord buffer
	// ---------------------------------------------------------------------------------------------

	bool Backend::EnsureAlphaUv()
	{
		if (alphaUv_)
			return true;
		if (!ready_ || failed_ || !alphaFault_.empty())
			return false;
		alphaUv_ = CreateBuffer(kAlphaUvBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, false);
		if (!alphaUv_) {
			SetAlphaFault(std::format("could not create the {} MB texcoord buffer", kAlphaUvBytes >> 20));
			return false;
		}
		alphaUv_->SetName(L"CS RayTracing alpha texcoords");
		alphaUvFree_.clear();
		alphaUvFree_[0] = static_cast<std::uint32_t>(kAlphaUvBytes / 8);
		alphaUvUsed_ = 0;
		alphaStats_.uvBytes = kAlphaUvBytes;
		alphaStats_.uvBytesUsed = 0;
		logger::info("[RayTracing] Alpha-tested casters: texcoord buffer {} MB", kAlphaUvBytes >> 20);
		return true;
	}

	bool Backend::AllocateAlphaUv(std::uint32_t a_count, std::uint32_t& o_offset)
	{
		if (a_count == 0 || !EnsureAlphaUv())
			return false;
		for (auto it = alphaUvFree_.begin(); it != alphaUvFree_.end(); ++it) {
			if (it->second < a_count)
				continue;
			o_offset = it->first;
			const std::uint32_t rest = it->second - a_count;
			alphaUvFree_.erase(it);
			if (rest)
				alphaUvFree_.emplace(o_offset + a_count, rest);
			alphaUvUsed_ += a_count;
			alphaStats_.uvBytesUsed = alphaUvUsed_ * 8;
			return true;
		}
		++alphaStats_.uvFull;
		return false;
	}

	void Backend::FreeAlphaUv(std::uint32_t a_offset, std::uint32_t a_count)
	{
		if (a_count)
			retiredAlphaUv_.push_back(DeferredFree{ RetireValue(), a_offset, a_count });
	}

	void Backend::CollectAlphaRetired(std::uint64_t a_completed)
	{
		std::scoped_lock alphaLock(alphaTexMutex_);  // (49c) also used from the loading-screen thread
		std::erase_if(retiredAlphaLayers_, [&](const DeferredFree& a_entry) {
			if (a_entry.fence > a_completed)
				return false;
			freeAlphaLayers_.push_back(a_entry.value);
			return true;
		});
		std::erase_if(retiredFineSlots_, [&](const DeferredFree& a_entry) {  // (R7 Q8)
			if (a_entry.fence > a_completed)
				return false;
			freeFineSlots_.push_back(a_entry.value);
			return true;
		});
		std::erase_if(retiredAlphaUv_, [&](const DeferredFree& a_entry) {
			if (a_entry.fence > a_completed)
				return false;
			alphaUvUsed_ -= std::min<std::uint64_t>(alphaUvUsed_, a_entry.count);
			if (alphaUv_) {
				// Back into the free list, merged with its neighbours.
				auto [it, inserted] = alphaUvFree_.emplace(a_entry.value, a_entry.count);
				if (inserted) {
					if (auto next = std::next(it); next != alphaUvFree_.end() && it->first + it->second == next->first) {
						it->second += next->second;
						alphaUvFree_.erase(next);
					}
					if (it != alphaUvFree_.begin()) {
						auto previous = std::prev(it);
						if (previous->first + previous->second == it->first) {
							previous->second += it->second;
							alphaUvFree_.erase(it);
						}
					}
				}
			}
			return true;
		});
		alphaStats_.uvBytesUsed = alphaUvUsed_ * 8;
	}

	// ---------------------------------------------------------------------------------------------
	// Textures
	// ---------------------------------------------------------------------------------------------

	bool Backend::EnsureAlphaLayers()
	{
		if (alphaLayers12_)
			return true;
		if (alphaLayersFailed_ || !ready_ || failed_ || !alphaFault_.empty())
			return false;
		// R8 where the driver shares it; four channels (and half the layers) otherwise.
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		std::uint32_t layers = 0;
		if (CheckSharedFormat(DXGI_FORMAT_R8_UNORM, true, false, "RayTracing alpha copies", false)) {
			format = DXGI_FORMAT_R8_UNORM;
			layers = 512;
		} else if (CheckSharedFormat(DXGI_FORMAT_R8G8B8A8_UNORM, true, false, "RayTracing alpha copies", false)) {
			format = DXGI_FORMAT_R8G8B8A8_UNORM;
			layers = 256;
		} else {
			alphaLayersFailed_ = true;
			logger::warn("[RayTracing] Alpha-tested casters: no shareable format for the 256x256 copies; only shareable textures are used");
			return false;
		}

		auto fail = [&](const char* a_what, HRESULT a_hr) {
			for (auto& uav : alphaLayerUavs_)
				uav.Reset();
			alphaLayers11_.Reset();
			alphaLayers12_.Reset();
			alphaLayersFailed_ = true;
			SetAlphaFault(std::format("{} failed ({})", a_what, Hr(a_hr)));
			return false;
		};

		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = desc.Height = kAlphaLayerSize;
		desc.MipLevels = kAlphaLayerMips;
		desc.ArraySize = layers;
		desc.Format = format;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
		HRESULT hr = device11_->CreateTexture2D(&desc, nullptr, &alphaLayers11_);
		if (FAILED(hr))
			return fail("CreateTexture2D (alpha copies)", hr);
		Util::SetResourceName(alphaLayers11_.Get(), "RayTracing AlphaCopies");
		for (std::uint32_t mip = 0; mip < kAlphaLayerMips; ++mip) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			uavDesc.Format = format;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
			uavDesc.Texture2DArray.MipSlice = mip;
			uavDesc.Texture2DArray.FirstArraySlice = 0;
			uavDesc.Texture2DArray.ArraySize = layers;
			if (FAILED(hr = device11_->CreateUnorderedAccessView(alphaLayers11_.Get(), &uavDesc, &alphaLayerUavs_[mip])))
				return fail("alpha copy views", hr);
		}
		ComPtr<IDXGIResource1> dxgiResource;
		if (FAILED(hr = alphaLayers11_.As(&dxgiResource)))
			return fail("IDXGIResource1 (alpha copies)", hr);
		HANDLE handle = nullptr;
		if (FAILED(hr = dxgiResource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handle)))
			return fail("CreateSharedHandle (alpha copies)", hr);
		hr = device_->OpenSharedHandle(handle, IID_PPV_ARGS(&alphaLayers12_));
		CloseHandle(handle);
		if (FAILED(hr))
			return fail("OpenSharedHandle (alpha copies)", hr);

		D3D11_BUFFER_DESC cbDesc{};
		cbDesc.ByteWidth = 16;
		cbDesc.Usage = D3D11_USAGE_DYNAMIC;
		cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		if (FAILED(hr = device11_->CreateBuffer(&cbDesc, nullptr, &alphaCopyCB_)))
			return fail("alpha copy constants", hr);
		D3D11_SAMPLER_DESC samplerDesc{};
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		samplerDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(hr = device11_->CreateSamplerState(&samplerDesc, &alphaCopySampler_)))
			return fail("alpha copy sampler", hr);

		auto cpu = descriptorHeap_->GetCPUDescriptorHandleForHeapStart();
		cpu.ptr += static_cast<SIZE_T>(descriptorSize_) * (kAlphaDescriptorBase - 1);
		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = format;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Texture2DArray.MipLevels = kAlphaLayerMips;
		srvDesc.Texture2DArray.ArraySize = layers;
		device_->CreateShaderResourceView(alphaLayers12_.Get(), &srvDesc, cpu);

		alphaLayerFormat_ = format;
		alphaLayerCount_ = layers;
		nextAlphaLayer_ = 0;
		freeAlphaLayers_.clear();
		std::uint64_t bytes = 0;
		for (std::uint32_t mip = 0; mip < kAlphaLayerMips; ++mip) {
			const std::uint64_t side = kAlphaLayerSize >> mip;
			bytes += side * side;
		}
		alphaStats_.layerBytes = bytes * layers * (format == DXGI_FORMAT_R8_UNORM ? 1 : 4);
		logger::info("[RayTracing] Alpha-tested casters: {} copy layers of 256x256 ({}, {:.1f} MB)", layers,
			format == DXGI_FORMAT_R8_UNORM ? "R8" : "RGBA8", static_cast<double>(alphaStats_.layerBytes) / (1024.0 * 1024.0));
		return true;
	}

	AlphaTexture Backend::AcquireAlphaTextureBody(ID3D11Texture2D* a_texture, ID3D11ShaderResourceView* a_view)
	{
		std::scoped_lock alphaLock(alphaTexMutex_);  // (49c) also used from the loading-screen thread
		if (!AlphaAvailable() || !a_texture || !a_view)
			return kInvalidAlphaTexture;
		if (const auto it = alphaTextureIndex_.find(a_texture); it != alphaTextureIndex_.end()) {
			++alphaTextures_[it->second].users;
			return it->second;
		}
		D3D11_TEXTURE2D_DESC desc{};
		a_texture->GetDesc(&desc);
		// Tiny textures are placeholders (a texture still loading, a missing file): a cut-out read from
		// them would turn the whole card into a solid quad, so the shape keeps its shadow-map shadow.
		if (desc.ArraySize != 1 || desc.SampleDesc.Count != 1 || (desc.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) || desc.Width < 16 || desc.Height < 16)
			return kInvalidAlphaTexture;

		AlphaTextureEntry entry;
		entry.texture11 = a_texture;
		entry.sourceSize = std::max(desc.Width, desc.Height);
		entry.sourceMips = std::max(desc.MipLevels, 1u);  // (47q)

		// A 256x256 alpha copy, made on D3D11 by RecordAlphaCopies.
		if (!EnsureAlphaLayers())
			return kInvalidAlphaTexture;
		std::uint32_t layer = UINT32_MAX;
		if (!freeAlphaLayers_.empty()) {
			layer = freeAlphaLayers_.back();
			freeAlphaLayers_.pop_back();
		} else if (nextAlphaLayer_ < alphaLayerCount_) {
			layer = nextAlphaLayer_++;
		}
		if (layer == UINT32_MAX) {
			++alphaStats_.layersFull;
			return kInvalidAlphaTexture;
		}
		entry.view11 = a_view;
		entry.gpuIndex = kAlphaFallbackBit | layer;
		entry.ready = false;

		entry.live = true;
		entry.users = 1;
		AlphaTexture handle;
		if (!freeAlphaTextures_.empty()) {
			handle = freeAlphaTextures_.back();
			freeAlphaTextures_.pop_back();
		} else {
			handle = static_cast<AlphaTexture>(alphaTextures_.size());
			alphaTextures_.emplace_back();
		}
		const bool pending = !entry.ready;
		alphaTextures_[handle] = std::move(entry);
		alphaTextureIndex_[a_texture] = handle;
		if (pending)
			alphaCopyQueue_.push_back(handle);
		if (fineRule_ && alphaTextures_[handle].sourceSize > kAlphaLayerSize) {
			alphaTextures_[handle].fineWanted = true;  // (R7 Q8) under the world rule: its 1024 copy too (made after the 256 one)
			fineCopyQueue_.push_back(handle);
		}
		UpdateAlphaTextureStats();
		return handle;
	}

	void Backend::ReleaseAlphaTexture(AlphaTexture a_texture)
	{
		RecScope rec_(recorder_, RecOp::ReleaseAlphaTexture, a_texture);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		std::scoped_lock alphaLock(alphaTexMutex_);  // (49c) also used from the loading-screen thread
		if (a_texture >= alphaTextures_.size() || !alphaTextures_[a_texture].live)
			return;
		auto& entry = alphaTextures_[a_texture];
		if (--entry.users > 0)
			return;
		alphaTextureIndex_.erase(entry.texture11.Get());
		if (entry.gpuIndex != UINT32_MAX) {
			retiredAlphaLayers_.push_back(DeferredFree{ RetireValue(), entry.gpuIndex & ~kAlphaFallbackBit, 0 });
			std::erase(alphaCopyQueue_, a_texture);
		}
		std::erase(fineCopyQueue_, a_texture);  // (R7 Q8)
		ReleaseFineCopy(entry);
		entry = {};
		freeAlphaTextures_.push_back(a_texture);
		UpdateAlphaTextureStats();
	}

	bool Backend::IsAlphaTextureReady(AlphaTexture a_texture) const
	{
		std::scoped_lock alphaLock(alphaTexMutex_);  // (49c) also used from the loading-screen thread
		return a_texture < alphaTextures_.size() && alphaTextures_[a_texture].live && alphaTextures_[a_texture].ready;
	}

	void Backend::RecordAlphaCopies(ID3D11ComputeShader* a_shader, std::uint32_t a_max)
	{
		RecScope rec_(recorder_, RecOp::RecordAlphaCopies, a_shader, a_max);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		std::scoped_lock alphaLock(alphaTexMutex_);  // (49c) also used from the loading-screen thread
		if (!a_shader || (alphaCopyQueue_.empty() && fineCopyQueue_.empty()) || !alphaLayers11_ || !alphaCopyCB_ || !alphaCopySampler_ || !context11_)
			return;
		auto* context = context11_.Get();
		ID3D11Buffer* cb = alphaCopyCB_.Get();
		ID3D11SamplerState* sampler = alphaCopySampler_.Get();
		ComPtr<ID3D11SamplerState> previousSampler;  // the game's compute sampler 0 is put back afterwards
		context->CSGetSamplers(0, 1, previousSampler.GetAddressOf());
		context->CSSetShader(a_shader, nullptr, 0);
		context->CSSetConstantBuffers(0, 1, &cb);
		context->CSSetSamplers(0, 1, &sampler);
		std::uint32_t made = 0;
		while (!alphaCopyQueue_.empty() && made < a_max) {
			const AlphaTexture handle = alphaCopyQueue_.front();
			alphaCopyQueue_.pop_front();
			if (handle >= alphaTextures_.size())
				continue;
			auto& entry = alphaTextures_[handle];
			if (!entry.live || entry.ready || !entry.view11 || !(entry.gpuIndex & kAlphaFallbackBit))
				continue;
			const std::uint32_t layer = entry.gpuIndex & ~kAlphaFallbackBit;
			ID3D11ShaderResourceView* source = entry.view11.Get();
			context->CSSetShaderResources(0, 1, &source);
			for (std::uint32_t mip = 0; mip < kAlphaLayerMips; ++mip) {
				const std::uint32_t side = kAlphaLayerSize >> mip;
				// The source mip closest to this copy mip's size (bilinear from there).
				const float lod = std::max(0.0f, std::log2(static_cast<float>(entry.sourceSize) / static_cast<float>(side)));
				D3D11_MAPPED_SUBRESOURCE mapped{};
				if (FAILED(context->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData)
					continue;
				const std::uint32_t values[4] = { layer, side, std::bit_cast<std::uint32_t>(lod), 0 };
				std::memcpy(mapped.pData, values, sizeof(values));
				context->Unmap(cb, 0);
				ID3D11UnorderedAccessView* uav = alphaLayerUavs_[mip].Get();
				context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
				context->Dispatch((side + 7) / 8, (side + 7) / 8, 1);
			}
			entry.ready = true;
			if (entry.sourceSize <= kAlphaLayerSize || !keepAlphaSources_)
				entry.view11.Reset();  // (R7 Q8, D9-55) larger sources keep their view only while Foliage (R7) runs (their 1024 copy may follow); with it off nothing is held
			++made;
		}
		// (R7 Q8) The 1024 copies, each weighing 4 of a_max (16 x the texels of a 256 copy, plus a texture creation), after the 256 ones (which
		// are what the old rules and a not-yet-made 1024 copy read).
		while (!fineCopyQueue_.empty() && made + 4 <= a_max) {
			const AlphaTexture handle = fineCopyQueue_.front();
			fineCopyQueue_.pop_front();
			if (handle >= alphaTextures_.size())
				continue;
			auto& entry = alphaTextures_[handle];
			if (!entry.live || !entry.fineWanted || entry.fineReady || entry.fineFailed)
				continue;
			RecordFineCopy(entry, a_shader);
			context->CSSetConstantBuffers(0, 1, &cb);
			context->CSSetSamplers(0, 1, &sampler);
			made += 4;
		}
		ID3D11ShaderResourceView* nullSrv = nullptr;
		ID3D11UnorderedAccessView* nullUav = nullptr;
		ID3D11Buffer* nullCb = nullptr;
		ID3D11SamplerState* restoreSampler = previousSampler.Get();
		context->CSSetShaderResources(0, 1, &nullSrv);
		context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
		context->CSSetConstantBuffers(0, 1, &nullCb);
		context->CSSetSamplers(0, 1, &restoreSampler);
		context->CSSetShader(nullptr, nullptr, 0);
		if (made)
			UpdateAlphaTextureStats();
	}

	void Backend::SetAlphaSourcesKept(bool a_keep)
	{
		std::scoped_lock alphaLock(alphaTexMutex_);
		if (keepAlphaSources_ && !a_keep) {
			for (auto& entry : alphaTextures_)
				if (entry.live && entry.ready)
					entry.view11.Reset();  // (D9-55) Foliage (R7) switched off: nothing kept for 1024 copies
		}
		keepAlphaSources_ = a_keep;
	}

	bool Backend::RecordFineCopy(AlphaTextureEntry& a_entry, ID3D11ComputeShader* a_shader)
	{
		// (R7 Q8, spec-r6-r8 3.1 "an assumption that does not hold") A world cut-out texture the D3D12 device cannot open reaches the trace as a
		// 256 x 256 copy: a 2K leaf atlas loses three mips, averaged before the binary test (the coverage bias of prefiltered alpha tests: Wyman
		// and McGuire, Hashed Alpha Testing, I3D 2017). The raster tests the full texture, so does DXR's alpha-tested shadow ray (any-hit / candidate
		// test on the material's own mask: Ray Tracing Gems ch. 20). This copy keeps min(source, 1024) texels a side with all mips, made on D3D11
		// by the same AlphaMaskCS (source mip nearest each copy mip, bilinear there: a 1024 copy of a <= 1024 source is texel-exact), shared with
		// D3D12 and read through the bindless table (no root signature change). Caller holds alphaTexMutex_ and has AlphaMaskCS bound.
		auto refuse = [&](const char* a_what, HRESULT a_hr) {
			if (a_what)
				logger::warn("[RayTracing] Alpha-tested casters: a 1024 copy failed: {} ({}); that texture keeps its 256 copy", a_what, Hr(a_hr));
			a_entry.fine11.Reset();
			a_entry.fine12.Reset();
			a_entry.fineFailed = true;
			++fineRefused_;
			return false;
		};
		if (!a_entry.view11 || !descriptorHeap_ || alphaLayerFormat_ == DXGI_FORMAT_UNKNOWN)
			return refuse(nullptr, S_OK);
		std::uint32_t slot = UINT32_MAX;
		if (fineLive_ < kAlphaFineMax) {
			if (!freeFineSlots_.empty()) {
				slot = freeFineSlots_.back();
				freeFineSlots_.pop_back();
			} else if (nextFineSlot_ < kAlphaTextureSlots)
				slot = nextFineSlot_++;
		}
		if (slot == UINT32_MAX)
			return refuse(nullptr, S_OK);
		const std::uint32_t size = std::min(kAlphaFineSize, std::bit_ceil(std::max(a_entry.sourceSize, 1u)));
		const std::uint32_t mips = static_cast<std::uint32_t>(std::bit_width(size));  // size .. 1
		auto giveBack = [&](const char* a_what, HRESULT a_hr) {
			freeFineSlots_.push_back(slot);  // never published: no GPU work can read it
			return refuse(a_what, a_hr);
		};

		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = desc.Height = size;
		desc.MipLevels = mips;
		desc.ArraySize = 1;
		desc.Format = alphaLayerFormat_;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
		HRESULT hr = device11_->CreateTexture2D(&desc, nullptr, &a_entry.fine11);
		if (FAILED(hr))
			return giveBack("CreateTexture2D", hr);
		Util::SetResourceName(a_entry.fine11.Get(), "RayTracing AlphaFineCopy");
		ComPtr<IDXGIResource1> dxgiResource;
		HANDLE handle = nullptr;
		if (FAILED(hr = a_entry.fine11.As(&dxgiResource)) ||
			FAILED(hr = dxgiResource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handle)))
			return giveBack("CreateSharedHandle", hr);
		hr = device_->OpenSharedHandle(handle, IID_PPV_ARGS(&a_entry.fine12));
		CloseHandle(handle);
		if (FAILED(hr))
			return giveBack("OpenSharedHandle", hr);

		// The copy: one dispatch per mip (the 256 copy's loop, layer 0 of a one-slice array view).
		auto* context = context11_.Get();
		ID3D11Buffer* cb = alphaCopyCB_.Get();
		ID3D11ShaderResourceView* source = a_entry.view11.Get();
		context->CSSetShader(a_shader, nullptr, 0);
		context->CSSetShaderResources(0, 1, &source);
		for (std::uint32_t mip = 0; mip < mips; ++mip) {
			const std::uint32_t side = std::max(size >> mip, 1u);
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			uavDesc.Format = alphaLayerFormat_;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
			uavDesc.Texture2DArray.MipSlice = mip;
			uavDesc.Texture2DArray.FirstArraySlice = 0;
			uavDesc.Texture2DArray.ArraySize = 1;
			ComPtr<ID3D11UnorderedAccessView> uav;
			if (FAILED(hr = device11_->CreateUnorderedAccessView(a_entry.fine11.Get(), &uavDesc, &uav)))
				return giveBack("CreateUnorderedAccessView", hr);
			const float lod = std::max(0.0f, std::log2(static_cast<float>(a_entry.sourceSize) / static_cast<float>(side)));
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (FAILED(hr = context->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData)
				return giveBack("Map (copy constants)", hr);
			const std::uint32_t values[4] = { 0u, side, std::bit_cast<std::uint32_t>(lod), 0 };
			std::memcpy(mapped.pData, values, sizeof(values));
			context->Unmap(cb, 0);
			ID3D11UnorderedAccessView* uavs[] = { uav.Get() };
			context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
			context->Dispatch((side + 7) / 8, (side + 7) / 8, 1);
		}
		ID3D11UnorderedAccessView* nullUav = nullptr;
		context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);

		// Its view in the bindless slot. R8: every channel reads red, so the trace's .a is the alpha (the RGBA copies hold alpha in all four).
		auto cpu = descriptorHeap_->GetCPUDescriptorHandleForHeapStart();
		cpu.ptr += static_cast<SIZE_T>(descriptorSize_) * (kAlphaDescriptorBase + slot);
		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = alphaLayerFormat_;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Shader4ComponentMapping = alphaLayerFormat_ == DXGI_FORMAT_R8_UNORM ? D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 0, 0, 0) : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Texture2D.MipLevels = mips;
		device_->CreateShaderResourceView(a_entry.fine12.Get(), &srvDesc, cpu);

		std::uint64_t bytes = 0;
		for (std::uint32_t mip = 0; mip < mips; ++mip) {
			const std::uint64_t side = std::max(size >> mip, 1u);
			bytes += side * side;
		}
		a_entry.fineBytes = bytes * (alphaLayerFormat_ == DXGI_FORMAT_R8_UNORM ? 1 : 4);
		a_entry.fineSlot = slot;
		a_entry.fineSize = size;
		a_entry.fineMips = mips;
		a_entry.fineReady = true;
		a_entry.view11.Reset();  // (D9-55) the source view has done its work
		++fineLive_;
		fineBytes_ += a_entry.fineBytes;
		++alphaInfoVersion_;  // ApplyAlphaRules points the world records at it on the next frame (after this D3D11 work, which the trace waits for)
		return true;
	}

	void Backend::ReleaseFineCopy(AlphaTextureEntry& a_entry)
	{
		// (R7 Q8) Caller holds alphaTexMutex_. The slot is reused after the fence of the last submission that could read it.
		if (a_entry.fineReady) {
			retiredFineSlots_.push_back(DeferredFree{ RetireValue(), a_entry.fineSlot, 0 });
			fineLive_ -= std::min<std::uint32_t>(fineLive_, 1);
			fineBytes_ -= std::min(fineBytes_, a_entry.fineBytes);
		}
		if (a_entry.fine12)
			Retire(a_entry.fine12, 0, nullptr);
		a_entry.fine12.Reset();
		a_entry.fine11.Reset();
		a_entry.fineSlot = UINT32_MAX;
		a_entry.fineReady = a_entry.fineWanted = false;
	}

	// ---------------------------------------------------------------------------------------------
	// Per-shape records
	// ---------------------------------------------------------------------------------------------

	std::uint32_t Backend::CreateAlphaInfoBody(BlasHandle a_blas, AlphaTexture a_texture, const AlphaMaterial& a_material)
	{
		if (a_blas >= blas_.size() || blas_[a_blas].uvOffset == UINT32_MAX)
			return kInvalidAlphaInfo;
		const std::uint32_t slot = CreateAlphaInfoAt(blas_[a_blas].uvOffset, blas_[a_blas].triangles, a_texture, a_material);
		if (slot != kInvalidAlphaInfo) {
			std::scoped_lock alphaLock(alphaTexMutex_);
			if (slot < alphaSource_.size())
				alphaSource_[slot].uvPerUnit = blas_[a_blas].uvPerUnit;  // (R7) the world record's texel density
		}
		return slot;
	}

	std::uint32_t Backend::CreateAlphaInfoAt(std::uint32_t a_uvOffset, std::uint32_t a_triangles, AlphaTexture a_texture, const AlphaMaterial& a_material)
	{
		std::scoped_lock alphaLock(alphaTexMutex_);  // (49c) also used from the loading-screen thread
		if (!AlphaAvailable() || a_uvOffset == UINT32_MAX || a_triangles == 0 || a_texture >= alphaTextures_.size() || !alphaTextures_[a_texture].live)
			return kInvalidAlphaInfo;
		std::uint32_t slot;
		if (!freeAlphaInfos_.empty()) {
			slot = freeAlphaInfos_.back();
			freeAlphaInfos_.pop_back();
		} else if (alphaInfos_.size() < kAlphaMaxInfos) {
			slot = static_cast<std::uint32_t>(alphaInfos_.size());
			alphaInfos_.emplace_back();
		} else {
			++alphaStats_.infosFull;
			return kInvalidAlphaInfo;
		}
		auto finite = [](float a_value, float a_fallback) { return std::isfinite(a_value) ? a_value : a_fallback; };
		AlphaInfoGpu info{};
		info.uvBase = a_uvOffset;
		info.triangles = a_triangles;
		info.texture = alphaTextures_[a_texture].gpuIndex;
		info.flags = a_material.flags & ~kAlphaRuleBits;  // (53af); (R3 / R4) the rule bits only from ApplyAlphaRules
		info.threshold = std::clamp(finite(a_material.threshold, 0.5f), 0.0f, 1.0f);
		info.alphaScale = std::clamp(finite(a_material.alphaScale, 1.0f), 0.0f, 4.0f);
		info.textureSize = static_cast<float>(alphaTextures_[a_texture].sourceSize);  // (47q)
		info.textureLevels = static_cast<float>(alphaTextures_[a_texture].sourceMips);
		info.uvTransform[0] = finite(a_material.uvTransform[0], 0.0f);
		info.uvTransform[1] = finite(a_material.uvTransform[1], 0.0f);
		info.uvTransform[2] = finite(a_material.uvTransform[2], 1.0f);
		info.uvTransform[3] = finite(a_material.uvTransform[3], 1.0f);
		alphaInfos_[slot] = info;
		if (alphaSource_.size() < alphaInfos_.size())
			alphaSource_.resize(alphaInfos_.size());
		alphaSource_[slot] = { a_material.flags, UINT32_MAX, 0 };  // (R3 / R4) CreateSkinAlphaInfoBody adds the shape
		alphaSource_[slot].texture = a_texture;  // (R7 Q8)
		++alphaInfoLive_;
		++alphaInfoVersion_;
		alphaStats_.infos = alphaInfoLive_;
		return slot;
	}

	void Backend::ReleaseAlphaInfo(std::uint32_t a_info)
	{
		RecScope rec_(recorder_, RecOp::ReleaseAlphaInfo, a_info);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		if (a_info >= alphaInfos_.size() || alphaInfos_[a_info].triangles == 0)
			return;
		// Each command context traces with its own copy of the table: the slot can be reused at once.
		alphaInfos_[a_info] = {};
		if (a_info < alphaSource_.size())
			alphaSource_[a_info] = {};
		freeAlphaInfos_.push_back(a_info);
		alphaInfoLive_ -= std::min<std::uint32_t>(alphaInfoLive_, 1);
		++alphaInfoVersion_;
		alphaStats_.infos = alphaInfoLive_;
	}

	bool Backend::EnsureAlphaInfoBuffer(CommandContext& a_context)
	{
		const auto count = static_cast<std::uint32_t>(alphaInfos_.size());
		if (count == 0)
			return false;
		if (!a_context.alphaInfoBuffer || a_context.alphaInfoCapacity < count) {
			if (a_context.alphaInfoBuffer) {
				// This context's previous submission has completed (it is the free one).
				a_context.alphaInfoBuffer->Unmap(0, nullptr);
				alphaStats_.infoBytes -= std::min<std::uint64_t>(alphaStats_.infoBytes, static_cast<std::uint64_t>(a_context.alphaInfoCapacity) * sizeof(AlphaInfoGpu));
				a_context.alphaInfoBuffer.Reset();
				a_context.alphaInfoMapped = nullptr;
				a_context.alphaInfoCapacity = 0;
			}
			const std::uint32_t capacity = alphaPrealloc_ ? std::max(kAlphaMaxInfos, count) : std::max<std::uint32_t>(256, std::bit_ceil(count));  // (49b) E: full size, never regrown
			a_context.alphaInfoBuffer = CreateBuffer(static_cast<std::uint64_t>(capacity) * sizeof(AlphaInfoGpu), D3D12_HEAP_TYPE_UPLOAD,
				D3D12_RESOURCE_STATE_GENERIC_READ, false);
			if (!a_context.alphaInfoBuffer || FAILED(a_context.alphaInfoBuffer->Map(0, nullptr, &a_context.alphaInfoMapped)) || !a_context.alphaInfoMapped) {
				a_context.alphaInfoBuffer.Reset();
				a_context.alphaInfoMapped = nullptr;
				SetAlphaFault("could not create the per-shape record buffer");
				return false;
			}
			a_context.alphaInfoBuffer->SetName(L"CS RayTracing alpha records");
			a_context.alphaInfoCapacity = capacity;
			a_context.alphaInfoVersion = 0;
			alphaStats_.infoBytes += static_cast<std::uint64_t>(capacity) * sizeof(AlphaInfoGpu);
		}
		if (a_context.alphaInfoVersion != alphaInfoVersion_) {
			std::memcpy(a_context.alphaInfoMapped, alphaInfos_.data(), static_cast<std::size_t>(count) * sizeof(AlphaInfoGpu));
			a_context.alphaInfoVersion = alphaInfoVersion_;
		}
		return true;
	}

	// (49b) Hitch fix E: every context's alpha record buffer made now at full size (kAlphaMaxInfos x 48 B), so a burst of new cut-out shapes after
	// arriving (0 -> 1373 records seen) never recreates one per context on successive frames. Contexts already holding a full-size buffer are kept;
	// a smaller one is replaced only while its context is free.
	void Backend::PreallocateAlphaInfoBuffers()
	{
		RecScope rec_(recorder_, RecOp::PreallocateAlphaInfoBuffers);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		if (!alphaPrealloc_ || !device_ || !ready_ || failed_)
			return;
		const std::uint64_t completed = fence_ ? fence_->GetCompletedValue() : 0;
		for (auto& context : contexts_) {
			if (context.alphaInfoBuffer && context.alphaInfoCapacity >= kAlphaMaxInfos)
				continue;
			if (context.alphaInfoBuffer) {
				if (!ContextFree(context, completed, AOCompleted()))
					continue;
				context.alphaInfoBuffer->Unmap(0, nullptr);
				alphaStats_.infoBytes -= std::min<std::uint64_t>(alphaStats_.infoBytes, static_cast<std::uint64_t>(context.alphaInfoCapacity) * sizeof(AlphaInfoGpu));
				context.alphaInfoBuffer.Reset();
				context.alphaInfoMapped = nullptr;
				context.alphaInfoCapacity = 0;
			}
			context.alphaInfoBuffer = CreateBuffer(static_cast<std::uint64_t>(kAlphaMaxInfos) * sizeof(AlphaInfoGpu), D3D12_HEAP_TYPE_UPLOAD,
				D3D12_RESOURCE_STATE_GENERIC_READ, false);
			if (!context.alphaInfoBuffer || FAILED(context.alphaInfoBuffer->Map(0, nullptr, &context.alphaInfoMapped)) || !context.alphaInfoMapped) {
				context.alphaInfoBuffer.Reset();
				context.alphaInfoMapped = nullptr;
				context.alphaInfoCapacity = 0;
				logger::warn("[RayTracing] Hitch fix: could not make a full-size alpha record buffer (it is made on first use instead)");
				return;
			}
			context.alphaInfoBuffer->SetName(L"CS RayTracing alpha records");
			context.alphaInfoCapacity = kAlphaMaxInfos;
			context.alphaInfoVersion = 0;
			alphaStats_.infoBytes += static_cast<std::uint64_t>(kAlphaMaxInfos) * sizeof(AlphaInfoGpu);
		}
	}

	void Backend::ReleaseAlphaResources()
	{
		RecScope rec_(recorder_, RecOp::ReleaseAlphaResources);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		std::scoped_lock alphaLock(alphaTexMutex_);  // (49c) also used from the loading-screen thread
		if (!AlphaIdle())
			return;
		if (!alphaUv_ && !alphaLayers12_ && alphaInfos_.empty())
			return;
		if (alphaUv_)
			Retire(alphaUv_, 0, nullptr);
		alphaUv_.Reset();
		alphaUvFree_.clear();
		retiredAlphaUv_.clear();
		alphaUvUsed_ = 0;
		if (alphaLayers12_)
			Retire(alphaLayers12_, 0, nullptr);
		alphaLayers12_.Reset();
		for (auto& uav : alphaLayerUavs_)
			uav.Reset();
		alphaLayers11_.Reset();
		alphaCopyCB_.Reset();
		alphaCopySampler_.Reset();
		alphaLayerFormat_ = DXGI_FORMAT_UNKNOWN;
		alphaLayerCount_ = 0;
		alphaLayersFailed_ = false;
		nextAlphaLayer_ = 0;
		freeAlphaLayers_.clear();
		retiredAlphaLayers_.clear();
		alphaCopyQueue_.clear();
		for (auto& entry : alphaTextures_)
			ReleaseFineCopy(entry);  // (R7 Q8)
		fineCopyQueue_.clear();
		alphaInfos_.clear();
		alphaSource_.clear();
		drawCopies_.clear();
		drawCopyKey_ = 0;
		freeAlphaInfos_.clear();
		++alphaInfoVersion_;
		alphaStats_.uvBytes = alphaStats_.uvBytesUsed = alphaStats_.layerBytes = 0;
		logger::info("[RayTracing] Alpha-tested casters: buffers released");
	}
}
