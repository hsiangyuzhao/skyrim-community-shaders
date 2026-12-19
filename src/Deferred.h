#pragma once

#include "Buffer.h"

#define ALBEDO RE::RENDER_TARGETS::kINDIRECT
#define SPECULAR RE::RENDER_TARGETS::kINDIRECT_DOWNSCALED
#define REFLECTANCE RE::RENDER_TARGETS::kRAWINDIRECT
#define NORMALROUGHNESS RE::RENDER_TARGETS::kRAWINDIRECT_DOWNSCALED
#define MASKS RE::RENDER_TARGETS::kRAWINDIRECT_PREVIOUS
// (A1 item 1) Was the unused alias MASKS2. R8_UNORM: the share of a pixel's direct diffuse a ray-traced answer shadowed this frame (Lighting
// SV_Target7, bound at slot 7 only while "AO: Ray Tracing Owns Direct-Light Occlusion" is on; read by the composite at t22).
#define DIRECT_OWN RE::RENDER_TARGETS::kRAWINDIRECT_PREVIOUS_DOWNSCALED

class Deferred
{
public:
	static Deferred* GetSingleton()
	{
		static Deferred singleton;
		return &singleton;
	}

	void SetupResources();
	void CopyShadowData();
	void ReflectionsPrepasses();
	void EarlyPrepasses();
	void StartDeferred();
	void OverrideBlendStates();
	void ResetBlendStates();
	void DeferredPasses();
	void EndDeferred();

	void PrepassPasses();

	void ClearShaderCache();

	/// a_aoOwner (A1 item 1): the RT_AO_DIRECT_OWNER variant. Both variants are made at the game start (PrecompileAllVariants, the unified queue) and at load (PrecompileLazyShaders); the switch selects one.
	ID3D11ComputeShader* GetComputeMainComposite(bool a_aoOwner = false);
	ID3D11ComputeShader* GetComputeMainCompositeInterior(bool a_aoOwner = false);
	/// (46p) Precompile Lazy Shaders: both composite variants now (main thread, outside the frame's passes).
	void PrecompileLazyShaders();
	/// (54o) Every composite variant the settings can reach, as tasks of the one compile queue (the game start).
	void PrecompileAllVariants();
	static std::vector<std::pair<const char*, const char*>> CompositeDefines(bool a_interior, bool a_aoSparesDirect, bool a_specOcc, bool a_aoOwner = false);

	ID3D11BlendState* deferredBlendStates[7][2][13][2];
	ID3D11BlendState* forwardBlendStates[7][2][13][2];

	RE::RENDER_TARGET forwardRenderTargets[4];

	ID3D11ComputeShader* mainCompositeCS = nullptr;
	ID3D11ComputeShader* mainCompositeInteriorCS = nullptr;
	ID3D11ComputeShader* mainCompositeOwnerCS = nullptr;          // (A1 item 1) RT_AO_DIRECT_OWNER
	ID3D11ComputeShader* mainCompositeOwnerInteriorCS = nullptr;  // (A1 item 1)
	/// (batch 37b, C-4) Whether the composite variants above were built with SSGI_AO_SPARES_DIRECT.
	bool compositeAoSparesDirect = false;
	/// (49a) RT Specular Occlusion: DeferredCompositeCS is compiled with RT_SPECOCC (both variants rebuilt once when it flips).
	bool compositeSpecOcc = false;

	bool deferredPass = false;

	// (batch 16, item 3) com_ptr, not raw: SetupResources re-runs on every render-target
	// recreation and used to overwrite these without a Release. A sampler state is a handful
	// of bytes, but it was the same shape as the leaks that mattered.
	winrt::com_ptr<ID3D11SamplerState> linearSampler;
	winrt::com_ptr<ID3D11SamplerState> pointSampler;

	struct alignas(16) PerGeometry
	{
		float4 VPOSOffset;
		float4 ShadowSampleParam;    // fPoissonRadiusScale / iShadowMapResolution in z and w
		float4 EndSplitDistances;    // cascade end distances int xyz, cascade count int z
		float4 StartSplitDistances;  // cascade start ditances int xyz, 4 int z
		float4 FocusShadowFadeParam;
		float4 DebugColor;
		float4 PropertyColor;
		float4 AlphaTestRef;
		float4 ShadowLightParam;  // Falloff in x, ShadowDistance squared in z
		DirectX::XMFLOAT4X3 FocusShadowMapProj[4];
		// Since PerGeometry is passed between c++ and hlsl, can't have different defines due to strong typing
		DirectX::XMFLOAT4X3 ShadowMapProj[2][3];
		DirectX::XMFLOAT4X3 CameraViewProjInverse[2];
	};
	STATIC_ASSERT_ALIGNAS_16(PerGeometry);

	// (batch 16, item 3) com_ptr, not raw: same re-entry, same missing Release.
	winrt::com_ptr<ID3D11ComputeShader> copyShadowCS;
	std::unique_ptr<Buffer> perShadow;
	ID3D11ShaderResourceView* shadowView = nullptr;

	/// (batch 38) The sun shadow capture shared by Volumetric Fog and Volumetric Shadows.
	/// CopyShadowData runs on the engine's directional shadow-mask draw, the one moment the
	/// sun's cascade array (PS t4) and its PerGeometry constants are both bound: it already
	/// copies the constants into perShadow (t19, VR-aware per-eye camera-relative matrices);
	/// from batch 38 it also keeps a reference to the cascade array so compute passes later in
	/// the frame can sample it. capturedShadowFrame is State::frameCount at capture, so a
	/// consumer can tell this frame's capture from one left over from the last exterior.
	winrt::com_ptr<ID3D11ShaderResourceView> capturedShadowMap;
	uint32_t capturedShadowFrame = UINT32_MAX;
	/// True if the capture was taken this frame or the previous one.
	[[nodiscard]] bool HasFreshShadowCapture() const;
	/// (53b) The engine's own sun cascades (PS t4 at the shadow-mask draw), not Ray Tracing's merge for the forward readers (t18):
	/// Volumetric Shadows' Soft Sun Shadows by Blocker Distance reads the blocker distances from the array the mask was drawn from.
	/// engineShadowFrame = State::frameCount at capture.
	winrt::com_ptr<ID3D11ShaderResourceView> engineShadowMap;
	uint32_t engineShadowFrame = UINT32_MAX;

	struct Hooks
	{
		struct Main_RenderShadowMaps
		{
			static void thunk();
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Main_RenderWorld
		{
			static void thunk(bool a1);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Main_RenderWorld_Start
		{
			static void thunk(RE::BSBatchRenderer* This, uint32_t StartRange, uint32_t EndRanges, uint32_t RenderFlags, int GeometryGroup);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Main_RenderWorld_BlendedDecals
		{
			static void thunk(RE::BSShaderAccumulator* This, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSCubeMapCamera_RenderCubemap
		{
			static void thunk(RE::NiAVObject* camera, int a2, bool a3, bool a4, bool a5);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Main_RenderFirstPersonView
		{
			static void thunk(bool a1, bool a2);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Renderer_ResetState
		{
			static void thunk(void* This);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		static void Install()
		{
			stl::write_vfunc<0x35, BSCubeMapCamera_RenderCubemap>(RE::VTABLE_BSCubeMapCamera[0]);

			stl::write_thunk_call<Main_RenderShadowMaps>(REL::RelocationID(35560, 36559).address() + REL::Relocate(0x2EC, 0x2EC, 0x248));

			stl::write_thunk_call<Main_RenderWorld>(REL::RelocationID(35560, 36559).address() + REL::Relocate(0x831, 0x841, 0x791));
			stl::write_thunk_call<Main_RenderWorld_Start>(REL::RelocationID(99938, 106583).address() + REL::Relocate(0x8E, 0x84));
			stl::write_thunk_call<Main_RenderWorld_BlendedDecals>(REL::RelocationID(99938, 106583).address() + REL::Relocate(0x319, 0x308, 0x321));

			if (!REL::Module::IsVR())
				stl::write_thunk_call<Main_RenderFirstPersonView>(REL::RelocationID(35560, 36559).address() + REL::Relocate(0x944, 0x954));

			stl::detour_thunk<Renderer_ResetState>(REL::RelocationID(75570, 77371));

			logger::info("[Deferred] Installed hooks");
		}
	};
};