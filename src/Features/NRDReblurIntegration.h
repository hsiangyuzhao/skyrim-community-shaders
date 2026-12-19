#pragma once

#include <EASTL/array.h>
#include <EASTL/vector.h>
#include <NRD.h>
#include <d3d11.h>
#include <memory>
#include <vector>
#include <winrt/base.h>
#include <wrl/client.h>

// Lightweight DX11-only NRD dispatcher — no NRI dependency.
// Manages internal pool textures, pipelines (DXBC), and the constant buffer.
// Callers bind named input/output resources via SetNamedResource before calling Dispatch.

class NRDReblurIntegration
{
public:
	NRDReblurIntegration() = default;
	~NRDReblurIntegration() { Shutdown(); }

	// identifier is an arbitrary uint32 tag for this denoiser (e.g. 0)
	bool Init(uint32_t halfWidth, uint32_t halfHeight, nrd::Denoiser denoiser, uint32_t identifier);
	/// (54o) The game start's precompile: every shader object of a_denoiser as tasks of the one compile queue (the ShaderCache's), kept for the
	/// session and shared by every instance (CreatePipelines takes them). Returns the number queued.
	static std::uint32_t Precompile(nrd::Denoiser a_denoiser, const char* a_label);
	void Shutdown();

	// Call when the render resolution changes (half-res width/height)
	void Resize(uint32_t halfWidth, uint32_t halfHeight);

	void SetCommonSettings(const nrd::CommonSettings& settings);
	void SetDenoiserSettings(const void* settings);

	// Bind a named NRD resource (SRV for inputs, UAV for outputs) before each Dispatch call.
	// Named resources = everything that is NOT PERMANENT_POOL / TRANSIENT_POOL.
	void SetNamedSRV(nrd::ResourceType type, ID3D11ShaderResourceView* srv);
	void SetNamedUAV(nrd::ResourceType type, ID3D11UnorderedAccessView* uav);

	ID3D11ShaderResourceView* GetValidationSRV() const { return m_validation.srv.get(); }
	uint32_t GetWidth() const { return m_width; }
	uint32_t GetHeight() const { return m_height; }

	// Execute all compute dispatches for this denoiser.
	//
	// (S1.2) Returns false if the denoiser did not run to completion — no instance, NRD
	// declined to produce a dispatch list, a pipeline is missing, or a dispatch's storage
	// binding resolved to null. A false return means the OUT_* surfaces do not hold this
	// frame's result: the caller must keep its undenoised input, must not consume those
	// surfaces, and must keep any pending accumulation reset pending, because NRD's own
	// history is now in an unknown state.
	//
	// A dispatch with an empty grid is skipped and is *not* a failure: NRD emits those on
	// purpose (e.g. a pass whose work is fully split-screened away).
	[[nodiscard]] bool Dispatch();

	bool IsValid() const { return m_instance != nullptr; }

	// (batch 36e) Row group under which this instance's dispatches appear in the overlay's
	// "Denoiser breakdown" (e.g. "NRD diffuse"). Must point at a string that outlives the
	// instance (a literal). Timing only; nothing about the dispatches changes.
	void SetTimingGroup(const char* a_group) { m_timingGroup = a_group; }

private:
	struct PoolTexture
	{
		winrt::com_ptr<ID3D11Texture2D> texture;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		winrt::com_ptr<ID3D11UnorderedAccessView> uav;
	};

	DXGI_FORMAT NRDFormatToDXGI(nrd::Format fmt);
	void CreatePoolTextures(uint32_t w, uint32_t h);
	void DestroyPoolTextures();
	void CreatePipelines();
	void DestroyPipelines();
	void CreateConstantBuffer(uint32_t maxSize);
	void CreateSamplers();
	void CreateValidationTexture();
	void DestroyValidationTexture();

	ID3D11View* ResolveResource(const nrd::ResourceDesc& res);

	nrd::Instance* m_instance = nullptr;
	nrd::Identifier m_identifier = 0;
	uint32_t m_width = 0, m_height = 0;
	bool m_validationEnabled = false;

	// Permanent pool (history) + transient pool (can alias between frames)
	eastl::vector<PoolTexture> m_permanentPool;
	eastl::vector<PoolTexture> m_transientPool;
	PoolTexture m_validation;
	// (46p) Save GPU Memory: transient pool textures shared between NRD instances (they only live inside one Denoise call; the
	// instances denoise one after another on the immediate context). This instance's hold on the shared entries.
	struct SharedTransient
	{
		PoolTexture texture;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		uint32_t width = 0, height = 0;
	};
	std::vector<std::shared_ptr<SharedTransient>> m_sharedTransient;
	static inline std::vector<std::weak_ptr<SharedTransient>> s_sharedTransient;  // every instance's (render thread only)

	// Per-pipeline DX11 compute shaders (indexed by PipelineDesc order)
	eastl::vector<winrt::com_ptr<ID3D11ComputeShader>> m_pipelines;
	// (batch 36e) [numthreads] X/Y of each pipeline, read from the DXBC by reflection, so the
	// breakdown can show how many pixels a dispatch covers (grid x group size).
	eastl::vector<eastl::array<uint32_t, 2>> m_pipelineGroupSize;
	const char* m_timingGroup = "NRD";

	// Single constant buffer, updated per-dispatch
	winrt::com_ptr<ID3D11Buffer> m_constantBuffer;
	uint32_t m_cbMaxSize = 0;

	// Samplers: [0]=NEAREST_CLAMP, [1]=LINEAR_CLAMP
	winrt::com_ptr<ID3D11SamplerState> m_samplers[2];

	// Named resource bindings provided by the caller
	ID3D11ShaderResourceView* m_namedSRV[static_cast<uint32_t>(nrd::ResourceType::TRANSIENT_POOL)] = {};
	ID3D11UnorderedAccessView* m_namedUAV[static_cast<uint32_t>(nrd::ResourceType::TRANSIENT_POOL)] = {};
};
