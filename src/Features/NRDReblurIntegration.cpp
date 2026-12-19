#include "NRDReblurIntegration.h"

#include "Globals.h"
#include "Utils/D3D.h"
#include "Utils/DenoiserTimers.h"
#include "Utils/RuntimeCompile.h"  // (54o)
#include "ShaderCache.h"           // (54o) the one compile queue
#include "Features/Upscaling.h"  // (46p) Save GPU Memory switches

#include <algorithm>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <d3d11shader.h>
#include <d3dcompiler.h>

namespace
{
	static const DXGI_FORMAT kNRDFormatTable[] = {
		DXGI_FORMAT_R8_UNORM,
		DXGI_FORMAT_R8_SNORM,
		DXGI_FORMAT_R8_UINT,
		DXGI_FORMAT_R8_SINT,
		DXGI_FORMAT_R8G8_UNORM,
		DXGI_FORMAT_R8G8_SNORM,
		DXGI_FORMAT_R8G8_UINT,
		DXGI_FORMAT_R8G8_SINT,
		DXGI_FORMAT_R8G8B8A8_UNORM,
		DXGI_FORMAT_R8G8B8A8_SNORM,
		DXGI_FORMAT_R8G8B8A8_UINT,
		DXGI_FORMAT_R8G8B8A8_SINT,
		DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
		DXGI_FORMAT_R16_UNORM,
		DXGI_FORMAT_R16_SNORM,
		DXGI_FORMAT_R16_UINT,
		DXGI_FORMAT_R16_SINT,
		DXGI_FORMAT_R16_FLOAT,
		DXGI_FORMAT_R16G16_UNORM,
		DXGI_FORMAT_R16G16_SNORM,
		DXGI_FORMAT_R16G16_UINT,
		DXGI_FORMAT_R16G16_SINT,
		DXGI_FORMAT_R16G16_FLOAT,
		DXGI_FORMAT_R16G16B16A16_UNORM,
		DXGI_FORMAT_R16G16B16A16_SNORM,
		DXGI_FORMAT_R16G16B16A16_UINT,
		DXGI_FORMAT_R16G16B16A16_SINT,
		DXGI_FORMAT_R16G16B16A16_FLOAT,
		DXGI_FORMAT_R32_UINT,
		DXGI_FORMAT_R32_SINT,
		DXGI_FORMAT_R32_FLOAT,
		DXGI_FORMAT_R32G32_UINT,
		DXGI_FORMAT_R32G32_SINT,
		DXGI_FORMAT_R32G32_FLOAT,
		DXGI_FORMAT_R32G32B32_UINT,
		DXGI_FORMAT_R32G32B32_SINT,
		DXGI_FORMAT_R32G32B32_FLOAT,
		DXGI_FORMAT_R32G32B32A32_UINT,
		DXGI_FORMAT_R32G32B32A32_SINT,
		DXGI_FORMAT_R32G32B32A32_FLOAT,
		DXGI_FORMAT_R10G10B10A2_UNORM,
		DXGI_FORMAT_R10G10B10A2_UINT,
		DXGI_FORMAT_R11G11B10_FLOAT,
		DXGI_FORMAT_R9G9B9E5_SHAREDEXP,
	};
	static_assert(ARRAYSIZE(kNRDFormatTable) == static_cast<uint32_t>(nrd::Format::MAX_NUM));
}

DXGI_FORMAT NRDReblurIntegration::NRDFormatToDXGI(nrd::Format fmt)
{
	auto idx = static_cast<uint32_t>(fmt);
	if (idx >= static_cast<uint32_t>(nrd::Format::MAX_NUM))
		return DXGI_FORMAT_UNKNOWN;
	return kNRDFormatTable[idx];
}

bool NRDReblurIntegration::Init(uint32_t halfWidth, uint32_t halfHeight, nrd::Denoiser denoiser, uint32_t identifier)
{
	Shutdown();

	m_identifier = identifier;
	m_width = halfWidth;
	m_height = halfHeight;

	nrd::DenoiserDesc denoiserDesc{ identifier, denoiser };
	nrd::InstanceCreationDesc desc{};
	desc.denoisers = &denoiserDesc;
	desc.denoisersNum = 1;

	if (nrd::CreateInstance(desc, m_instance) != nrd::Result::SUCCESS) {
		logger::error("NRDReblurIntegration: CreateInstance failed");
		return false;
	}

	CreatePipelines();
	CreateSamplers();
	CreatePoolTextures(halfWidth, halfHeight);

	const auto& instanceDesc = *nrd::GetInstanceDesc(*m_instance);
	CreateConstantBuffer(instanceDesc.constantBufferMaxDataSize);

	logger::info("NRDReblurIntegration: initialized {}x{}", halfWidth, halfHeight);
	return true;
}

void NRDReblurIntegration::Shutdown()
{
	DestroyPipelines();
	DestroyPoolTextures();
	DestroyValidationTexture();
	m_constantBuffer = nullptr;
	for (auto& s : m_samplers)
		s = nullptr;
	if (m_instance) {
		nrd::DestroyInstance(*m_instance);
		m_instance = nullptr;
	}
}

void NRDReblurIntegration::Resize(uint32_t halfWidth, uint32_t halfHeight)
{
	if (m_width == halfWidth && m_height == halfHeight)
		return;
	m_width = halfWidth;
	m_height = halfHeight;
	DestroyPoolTextures();
	CreatePoolTextures(halfWidth, halfHeight);
	DestroyValidationTexture();
}

void NRDReblurIntegration::SetCommonSettings(const nrd::CommonSettings& settings)
{
	if (m_instance) {
		m_validationEnabled = settings.enableValidation;
		if (m_validationEnabled) {
			CreateValidationTexture();
			SetNamedUAV(nrd::ResourceType::OUT_VALIDATION, m_validation.uav.get());
		}
		nrd::SetCommonSettings(*m_instance, settings);
	}
}

void NRDReblurIntegration::SetDenoiserSettings(const void* settings)
{
	if (m_instance)
		nrd::SetDenoiserSettings(*m_instance, m_identifier, settings);
}

void NRDReblurIntegration::SetNamedSRV(nrd::ResourceType type, ID3D11ShaderResourceView* srv)
{
	auto idx = static_cast<uint32_t>(type);
	if (idx < static_cast<uint32_t>(nrd::ResourceType::TRANSIENT_POOL))
		m_namedSRV[idx] = srv;
}

void NRDReblurIntegration::SetNamedUAV(nrd::ResourceType type, ID3D11UnorderedAccessView* uav)
{
	auto idx = static_cast<uint32_t>(type);
	if (idx < static_cast<uint32_t>(nrd::ResourceType::TRANSIENT_POOL))
		m_namedUAV[idx] = uav;
}

ID3D11View* NRDReblurIntegration::ResolveResource(const nrd::ResourceDesc& res)
{
	auto typeIdx = static_cast<uint32_t>(res.type);

	if (res.type == nrd::ResourceType::PERMANENT_POOL) {
		auto& pt = m_permanentPool[res.indexInPool];
		return (res.descriptorType == nrd::DescriptorType::TEXTURE) ? (ID3D11View*)pt.srv.get() : (ID3D11View*)pt.uav.get();
	}
	if (res.type == nrd::ResourceType::TRANSIENT_POOL) {
		auto& tt = m_transientPool[res.indexInPool];
		return (res.descriptorType == nrd::DescriptorType::TEXTURE) ? (ID3D11View*)tt.srv.get() : (ID3D11View*)tt.uav.get();
	}

	// Named resource
	if (typeIdx < static_cast<uint32_t>(nrd::ResourceType::TRANSIENT_POOL)) {
		if (res.descriptorType == nrd::DescriptorType::TEXTURE)
			return m_namedSRV[typeIdx];
		else
			return m_namedUAV[typeIdx];
	}

	return nullptr;
}

bool NRDReblurIntegration::Dispatch()
{
	if (!m_instance)
		return false;

	auto context = globals::d3d::context;
	const auto& instanceDesc = *nrd::GetInstanceDesc(*m_instance);

	const nrd::DispatchDesc* dispatchDescs = nullptr;
	uint32_t dispatchNum = 0;
	if (nrd::GetComputeDispatches(*m_instance, &m_identifier, 1, dispatchDescs, dispatchNum) != nrd::Result::SUCCESS ||
		!dispatchDescs || dispatchNum == 0) {
		// (S1.2) NRD refused to schedule. Nothing has been written, so the caller must not
		// treat the OUT_* surfaces as this frame's result.
		logger::warn("NRDReblurIntegration: GetComputeDispatches produced no work for identifier {}", m_identifier);
		memset(m_namedSRV, 0, sizeof(m_namedSRV));
		memset(m_namedUAV, 0, sizeof(m_namedUAV));
		return false;
	}

	// (S1.2) Any skipped dispatch makes the whole denoiser's output meaningless, not merely
	// incomplete: REBLUR's passes feed one another and its permanent pool is written in
	// place, so a hole in the chain corrupts the history as well as the frame. The loop
	// therefore aborts on the first missing pipeline or unresolved storage binding rather
	// than pressing on with `continue`.
	bool ok = true;
	static bool s_debugLogged = false;

	for (uint32_t di = 0; di < dispatchNum; di++) {
		const auto& dispatch = dispatchDescs[di];

		if (!s_debugLogged) {
			bool pipelineValid = dispatch.pipelineIndex < static_cast<uint32_t>(m_pipelines.size()) && m_pipelines[dispatch.pipelineIndex];
			// Log null UAVs for this dispatch
			const auto& pipeline = instanceDesc.pipelines[dispatch.pipelineIndex < m_pipelines.size() ? dispatch.pipelineIndex : 0];
			uint32_t resIdx2 = 0;
			bool hasNullUAV = false;
			for (uint32_t ri = 0; ri < pipeline.resourceRangesNum; ri++) {
				const auto& range2 = pipeline.resourceRanges[ri];
				for (uint32_t k = 0; k < range2.descriptorsNum; k++, resIdx2++) {
					if (range2.descriptorType == nrd::DescriptorType::STORAGE_TEXTURE) {
						auto* v = ResolveResource(dispatch.resources[resIdx2]);
						if (!v)
							hasNullUAV = true;
					}
				}
			}
			logger::debug("NRD dispatch[{}] '{}' pipeline={} valid={} grid={}x{} nullUAV={}", di, dispatch.name ? dispatch.name : "?", dispatch.pipelineIndex, pipelineValid, dispatch.gridWidth, dispatch.gridHeight, hasNullUAV);
		}

		if (!dispatch.gridWidth || !dispatch.gridHeight)
			continue;

		// Set compute shader
		if (dispatch.pipelineIndex >= static_cast<uint32_t>(m_pipelines.size()) || !m_pipelines[dispatch.pipelineIndex]) {
			logger::error("NRDReblurIntegration: dispatch '{}' wants pipeline {} which does not exist; aborting denoiser {}",
				dispatch.name ? dispatch.name : "?", dispatch.pipelineIndex, m_identifier);
			ok = false;
			break;
		}

		// (S1.2) Validate before binding anything. A null storage binding means the pass
		// would write nowhere, so the passes after it would read undefined data and the
		// permanent pool would end the frame inconsistent with its own history length.
		{
			const auto& validatePipeline = instanceDesc.pipelines[dispatch.pipelineIndex];
			uint32_t validateIdx = 0;
			bool missing = false;
			for (uint32_t ri = 0; ri < validatePipeline.resourceRangesNum && !missing; ri++) {
				const auto& range = validatePipeline.resourceRanges[ri];
				for (uint32_t k = 0; k < range.descriptorsNum; k++, validateIdx++) {
					if (range.descriptorType == nrd::DescriptorType::STORAGE_TEXTURE &&
						!ResolveResource(dispatch.resources[validateIdx])) {
						missing = true;
						break;
					}
				}
			}
			if (missing) {
				logger::error("NRDReblurIntegration: dispatch '{}' has an unbound storage resource; aborting denoiser {}",
					dispatch.name ? dispatch.name : "?", m_identifier);
				ok = false;
				break;
			}
		}

		context->CSSetShader(m_pipelines[dispatch.pipelineIndex].get(), nullptr, 0);

		// Update constant buffer
		if (dispatch.constantBufferDataSize && dispatch.constantBufferData && m_constantBuffer) {
			if (!dispatch.constantBufferDataMatchesPreviousDispatch) {
				D3D11_MAPPED_SUBRESOURCE mapped{};
				if (SUCCEEDED(context->Map(m_constantBuffer.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
					memcpy(mapped.pData, dispatch.constantBufferData, dispatch.constantBufferDataSize);
					context->Unmap(m_constantBuffer.get(), 0);
				}
			}
			auto cb = m_constantBuffer.get();
			context->CSSetConstantBuffers(instanceDesc.constantBufferRegisterIndex, 1, &cb);
		}

		// Bind samplers
		{
			ID3D11SamplerState* samplers[2] = { m_samplers[0].get(), m_samplers[1].get() };
			context->CSSetSamplers(instanceDesc.samplersBaseRegisterIndex, 2, samplers);
		}

		// Walk resource ranges and separate SRVs / UAVs
		const auto& pipeline = instanceDesc.pipelines[dispatch.pipelineIndex];
		uint32_t resIdx = 0;
		uint32_t srvSlot = instanceDesc.resourcesBaseRegisterIndex;
		uint32_t uavSlot = instanceDesc.resourcesBaseRegisterIndex;

		for (uint32_t ri = 0; ri < pipeline.resourceRangesNum; ri++) {
			const auto& range = pipeline.resourceRanges[ri];

			if (range.descriptorType == nrd::DescriptorType::TEXTURE) {
				// SRVs
				eastl::vector<ID3D11ShaderResourceView*> srvs(range.descriptorsNum, nullptr);
				for (uint32_t k = 0; k < range.descriptorsNum; k++, resIdx++) {
					auto* view = ResolveResource(dispatch.resources[resIdx]);
					srvs[k] = static_cast<ID3D11ShaderResourceView*>(view);
				}
				context->CSSetShaderResources(srvSlot, range.descriptorsNum, srvs.data());
				srvSlot += range.descriptorsNum;
			} else {
				// UAVs
				eastl::vector<ID3D11UnorderedAccessView*> uavs(range.descriptorsNum, nullptr);
				for (uint32_t k = 0; k < range.descriptorsNum; k++, resIdx++) {
					auto* view = ResolveResource(dispatch.resources[resIdx]);
					uavs[k] = static_cast<ID3D11UnorderedAccessView*>(view);
				}
				context->CSSetUnorderedAccessViews(uavSlot, range.descriptorsNum, uavs.data(), nullptr);
				uavSlot += range.descriptorsNum;
			}
		}

		{
			// (batch 36e) One row per NRD dispatch in the overlay's "Denoiser breakdown", named
			// by NRD itself. Two GPU timestamps around the call while that section is open,
			// nothing at all otherwise.
			int timingToken = -1;
			auto* denoiserTimers = Util::DenoiserTimers::GetSingleton();
			if (denoiserTimers->IsRecording()) {
				std::string_view passName = dispatch.name ? std::string_view(dispatch.name) : std::string_view("?");
				if (const auto sep = passName.rfind("::"); sep != std::string_view::npos)
					passName.remove_prefix(sep + 2);
				// (batch 36f) NRD's "Clear (f)" / "Clear (ui)" dispatches run once per history surface,
				// and only on a reset. Numbered one row per call they took dozens of rows that read "-"
				// every other frame; one row per instance, with the call count, says the same thing.
				const bool oneTimeClear = passName.starts_with("Clear");
				if (oneTimeClear)
					passName = "One-time clears";
				const auto& groupSize = m_pipelineGroupSize[dispatch.pipelineIndex];
				timingToken = denoiserTimers->Begin(m_timingGroup, passName, dispatch.gridWidth, dispatch.gridHeight,
					dispatch.gridWidth * groupSize[0], dispatch.gridHeight * groupSize[1], oneTimeClear);
			}
			context->Dispatch(dispatch.gridWidth, dispatch.gridHeight, 1);
			denoiserTimers->End(timingToken);
		}

		// Clear bindings
		{
			static ID3D11ShaderResourceView* nullSRVs[32] = {};
			static ID3D11UnorderedAccessView* nullUAVs[16] = {};
			context->CSSetShaderResources(instanceDesc.resourcesBaseRegisterIndex, srvSlot, nullSRVs);
			context->CSSetUnorderedAccessViews(instanceDesc.resourcesBaseRegisterIndex, uavSlot, nullUAVs, nullptr);
		}
	}

	// Clear named bindings for next frame
	memset(m_namedSRV, 0, sizeof(m_namedSRV));
	memset(m_namedUAV, 0, sizeof(m_namedUAV));

	if (!s_debugLogged) {
		logger::debug("NRD dispatch complete: {} total dispatches, {} pipelines", dispatchNum, m_pipelines.size());
		s_debugLogged = true;
	}

	context->CSSetShader(nullptr, nullptr, 0);
	return ok;
}

void NRDReblurIntegration::CreatePoolTextures(uint32_t w, uint32_t h)
{
	auto device = globals::d3d::device;
	const auto& instanceDesc = *nrd::GetInstanceDesc(*m_instance);

	uint32_t totalSize = instanceDesc.permanentPoolSize + instanceDesc.transientPoolSize;
	m_permanentPool.resize(instanceDesc.permanentPoolSize);
	m_transientPool.resize(instanceDesc.transientPoolSize);

	for (uint32_t i = 0; i < totalSize; i++) {
		bool isPermanent = (i < instanceDesc.permanentPoolSize);
		uint32_t poolIdx = isPermanent ? i : (i - instanceDesc.permanentPoolSize);
		const auto& texDesc = isPermanent ? instanceDesc.permanentPool[poolIdx] : instanceDesc.transientPool[poolIdx];

		DXGI_FORMAT fmt = NRDFormatToDXGI(texDesc.format);
		if (fmt == DXGI_FORMAT_UNKNOWN)
			continue;

		uint32_t tw = (w + texDesc.downsampleFactor - 1) / texDesc.downsampleFactor;
		uint32_t th = (h + texDesc.downsampleFactor - 1) / texDesc.downsampleFactor;

		D3D11_TEXTURE2D_DESC d3dDesc{};
		d3dDesc.Width = tw;
		d3dDesc.Height = th;
		d3dDesc.MipLevels = 1;
		d3dDesc.ArraySize = 1;
		d3dDesc.Format = fmt;
		d3dDesc.SampleDesc.Count = 1;
		d3dDesc.Usage = D3D11_USAGE_DEFAULT;
		d3dDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

		PoolTexture& pt = isPermanent ? m_permanentPool[poolIdx] : m_transientPool[poolIdx];
		// (46p) Save GPU Memory (always, 47m): a transient texture of the same format and size another instance (or nobody in this
		// one) holds is shared (transient contents never outlive a Denoise call).
		if (!isPermanent) {
			std::shared_ptr<SharedTransient> found;
			for (auto& weak : s_sharedTransient) {
				auto entry = weak.lock();
				if (!entry || entry->format != fmt || entry->width != tw || entry->height != th)
					continue;
				if (std::find(m_sharedTransient.begin(), m_sharedTransient.end(), entry) != m_sharedTransient.end())
					continue;  // already one of this instance's slots
				found = std::move(entry);
				break;
			}
			if (found) {
				pt = found->texture;
				m_sharedTransient.push_back(std::move(found));
				continue;
			}
		}
		DX::ThrowIfFailed(device->CreateTexture2D(&d3dDesc, nullptr, pt.texture.put()));

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = fmt;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = 1;
		DX::ThrowIfFailed(device->CreateShaderResourceView(pt.texture.get(), &srvDesc, pt.srv.put()));

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = fmt;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		DX::ThrowIfFailed(device->CreateUnorderedAccessView(pt.texture.get(), &uavDesc, pt.uav.put()));
		if (!isPermanent) {
			auto entry = std::make_shared<SharedTransient>();
			entry->texture = pt;
			entry->format = fmt;
			entry->width = tw;
			entry->height = th;
			s_sharedTransient.push_back(entry);
			m_sharedTransient.push_back(std::move(entry));
		}
	}
}

void NRDReblurIntegration::DestroyPoolTextures()
{
	m_permanentPool.clear();
	m_transientPool.clear();
	m_sharedTransient.clear();  // (46p)
	std::erase_if(s_sharedTransient, [](const std::weak_ptr<SharedTransient>& a_entry) { return a_entry.expired(); });
}

void NRDReblurIntegration::CreateValidationTexture()
{
	if (m_validation.texture)
		return;

	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = m_width;
	desc.Height = m_height;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	auto device = globals::d3d::device;
	DX::ThrowIfFailed(device->CreateTexture2D(&desc, nullptr, m_validation.texture.put()));
	DX::ThrowIfFailed(device->CreateShaderResourceView(m_validation.texture.get(), nullptr, m_validation.srv.put()));
	DX::ThrowIfFailed(device->CreateUnorderedAccessView(m_validation.texture.get(), nullptr, m_validation.uav.put()));
	Util::SetResourceName(m_validation.texture.get(), "NRD::Validation");
}

void NRDReblurIntegration::DestroyValidationTexture()
{
	m_validation = {};
	m_validationEnabled = false;
}

namespace
{
	// (54o) NRD's shader objects, made once per session by tasks of the one compile queue (the ShaderCache's) at the game start, and shared by
	// every instance (REBLUR diffuse / specular, SIGMA): an instance made again for a new render size finds them made. Keyed by the DXBC's
	// content (FNV-1a 64 and size), so it does not depend on where NRD keeps its bytecode.
	struct NrdShaderCache
	{
		std::mutex mutex;
		std::unordered_map<std::uint64_t, winrt::com_ptr<ID3D11ComputeShader>> shaders;
	};
	NrdShaderCache& Cache()
	{
		static NrdShaderCache* cache = new NrdShaderCache();  // never destroyed (a task may still run at process exit)
		return *cache;
	}
	std::uint64_t DxbcKey(const void* a_code, std::size_t a_size)
	{
		std::uint64_t h = 1469598103934665603ull;
		const auto* p = static_cast<const std::uint8_t*>(a_code);
		for (std::size_t i = 0; i < a_size; ++i)
			h = (h ^ p[i]) * 1099511628211ull;
		return h ^ (static_cast<std::uint64_t>(a_size) << 1);
	}
	winrt::com_ptr<ID3D11ComputeShader> Cached(std::uint64_t a_key)
	{
		auto& c = Cache();
		std::scoped_lock lock(c.mutex);
		const auto it = c.shaders.find(a_key);
		return it != c.shaders.end() ? it->second : nullptr;
	}
	bool MakeShader(std::uint64_t a_key, const std::vector<std::uint8_t>& a_code)
	{
		winrt::com_ptr<ID3D11ComputeShader> shader;
		if (FAILED(globals::d3d::device->CreateComputeShader(a_code.data(), a_code.size(), nullptr, shader.put())) || !shader)
			return false;
		auto& c = Cache();
		std::scoped_lock lock(c.mutex);
		c.shaders.emplace(a_key, std::move(shader));
		return true;
	}
}

std::uint32_t NRDReblurIntegration::Precompile(nrd::Denoiser a_denoiser, const char* a_label)
{
	// A throw-away instance only to read the pipelines' DXBC (CPU only; no D3D11 object), then one task per shader not made yet.
	nrd::DenoiserDesc denoiserDesc{ 0, a_denoiser };
	nrd::InstanceCreationDesc desc{};
	desc.denoisers = &denoiserDesc;
	desc.denoisersNum = 1;
	nrd::Instance* instance = nullptr;
	if (nrd::CreateInstance(desc, instance) != nrd::Result::SUCCESS || !instance) {
		logger::warn("[Precompile] NRD {}: CreateInstance failed; its shaders are made when it starts", a_label);
		return 0;
	}
	const auto& instanceDesc = *nrd::GetInstanceDesc(*instance);
	std::uint32_t queued = 0;
	for (uint32_t i = 0; i < instanceDesc.pipelinesNum; i++) {
		const auto& dxbc = instanceDesc.pipelines[i].computeShaderDXBC;
		if (!dxbc.bytecode || !dxbc.size)
			continue;
		const std::uint64_t key = DxbcKey(dxbc.bytecode, static_cast<std::size_t>(dxbc.size));
		if (Cached(key))
			continue;
		const auto* bytes = static_cast<const std::uint8_t*>(dxbc.bytecode);
		std::vector<std::uint8_t> code(bytes, bytes + dxbc.size);
		globals::shaderCache->SubmitWork(SIE::ShaderCompilationTask::Kind::Utility, std::format("NRD {} shader {}", a_label, i), 50.0,
			[key, code = std::move(code)]() { return MakeShader(key, code); });
		++queued;
	}
	nrd::DestroyInstance(*instance);
	logger::info("[Precompile] NRD {}: {} shader objects queued", a_label, queued);
	return queued;
}

void NRDReblurIntegration::CreatePipelines()
{
	// (54o) The shader objects come from the session cache (made by the game start's precompile, Precompile); one missing (a precompile that
	// did not run) is made as a task of the one compile queue that this thread waits for, recorded by RuntimeCompile.
	const auto& instanceDesc = *nrd::GetInstanceDesc(*m_instance);

	m_pipelines.resize(instanceDesc.pipelinesNum);
	m_pipelineGroupSize.assign(instanceDesc.pipelinesNum, eastl::array<uint32_t, 2>{ 0u, 0u });
	for (uint32_t i = 0; i < instanceDesc.pipelinesNum; i++) {
		const auto& pipeline = instanceDesc.pipelines[i];
		const auto& dxbc = pipeline.computeShaderDXBC;
		if (!dxbc.bytecode || !dxbc.size)
			continue;
		const std::uint64_t key = DxbcKey(dxbc.bytecode, static_cast<std::size_t>(dxbc.size));
		m_pipelines[i] = Cached(key);
		if (!m_pipelines[i]) {
			Util::RuntimeCompile::Scope compileScope(Util::RuntimeCompile::Kind::kD3D11Create, std::format("NRD shader {} (not precompiled)", i));
			const auto* bytes = static_cast<const std::uint8_t*>(dxbc.bytecode);
			const std::vector<std::uint8_t> code(bytes, bytes + dxbc.size);
			globals::shaderCache->RunWork(SIE::ShaderCompilationTask::Kind::Utility, std::format("NRD shader {}", i), [&]() { return MakeShader(key, code); });
			m_pipelines[i] = Cached(key);
			if (!m_pipelines[i])
				DX::ThrowIfFailed(E_FAIL);
		}

		// (batch 36e) Group size for the overlay's coverage column. Read once here; a failed
		// reflection only leaves the column at "groups x ?" and touches nothing else.
		winrt::com_ptr<ID3D11ShaderReflection> reflection;
		if (SUCCEEDED(D3DReflect(dxbc.bytecode, static_cast<SIZE_T>(dxbc.size), IID_PPV_ARGS(reflection.put())))) {
			UINT x = 0, y = 0, z = 0;
			reflection->GetThreadGroupSize(&x, &y, &z);
			m_pipelineGroupSize[i] = { x, y };
		}
	}
}

void NRDReblurIntegration::DestroyPipelines()
{
	m_pipelines.clear();
	m_pipelineGroupSize.clear();
}

void NRDReblurIntegration::CreateConstantBuffer(uint32_t maxSize)
{
	if (!maxSize)
		return;

	m_cbMaxSize = maxSize;
	D3D11_BUFFER_DESC desc{};
	desc.ByteWidth = (maxSize + 15) & ~15u;  // align to 16 bytes
	desc.Usage = D3D11_USAGE_DYNAMIC;
	desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	DX::ThrowIfFailed(globals::d3d::device->CreateBuffer(&desc, nullptr, m_constantBuffer.put()));
}

void NRDReblurIntegration::CreateSamplers()
{
	auto device = globals::d3d::device;

	D3D11_SAMPLER_DESC desc{};
	desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	desc.MaxAnisotropy = 1;
	desc.MinLOD = 0;
	desc.MaxLOD = D3D11_FLOAT32_MAX;

	desc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
	DX::ThrowIfFailed(device->CreateSamplerState(&desc, m_samplers[0].put()));  // NEAREST

	desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	DX::ThrowIfFailed(device->CreateSamplerState(&desc, m_samplers[1].put()));  // LINEAR
}
