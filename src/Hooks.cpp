#include "Hooks.h"
#include "Features/Upscaling/WorldCamera.h"  // (54o) the one world-camera read

#include "EngineFixes/LandscapeSeamsFix.h"
#include "EngineFixes/WndProcPseudoHandleFix.h"

#include "ShaderTools/BSShaderHooks.h"

#include "Deferred.h"
#include "EngineFix.h"
#include "Feature.h"
#include "Features/Upscaling/MotionVectors.h"
#include "Globals.h"
#include "Menu.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/FrameTrace.h"
#include "Utils/RuntimeCompile.h"  // (54o)
#include "Utils/D3D.h"              // (54o) PrecompileShaderVariant, ShaderObjectCounts
#include "Utils/LatencyPacer.h"
#include "Utils/Screenshot.h"
#include "TruePBR.h"
#include "Util.h"
#include "Utils/ABCompare.h"
#include "Utils/Batch39Engine.h"
#include "Utils/DenoiserTimers.h"
#include "Utils/EngineTiming.h"
#include "Utils/GpuPhaseTimeline.h"
#include "Utils/GpuTimers.h"
#include "Utils/WorldTiming.h"

#include "Features/CloudShadows.h"  // (54q-cloudfix4) capture-origin diagnostics
#include "Features/DynamicCubemaps.h"
#include "Features/GrassOptimizations.h"
#include "Features/InteriorSun.h"
#include "Features/LightLimitFix.h"
#include "Features/LinearLighting.h"
#include "Features/LODBlending.h"
#include "Features/Skin.h"
#include "Features/TerrainHelper.h"
#include "Features/Upscaling.h"
#include "Features/VR.h"
#include "Features/VolumetricLighting.h"
#include "Deferred.h"                       // (46p) Precompile Lazy Shaders
#include "Features/NRDReblurIntegration.h"  // (54o) NRD's shader objects at the game start
#include "Features/RayTracing.h"
#include "Features/RenderDoc.h"  // (53k)
#include "Features/ScreenSpaceShadows.h"
#include "Features/ScreenSpaceRayTracing.h"  // (54o) is REBLUR selectable

#include "ShaderTools/BSShaderHooks.h"

std::unordered_map<void*, std::pair<std::unique_ptr<uint8_t[]>, size_t>> ShaderBytecodeMap;

void RegisterShaderBytecode(void* Shader, const void* Bytecode, size_t BytecodeLength)
{
	// Grab a copy since the pointer isn't going to be valid forever
	auto codeCopy = std::make_unique<uint8_t[]>(BytecodeLength);
	memcpy(codeCopy.get(), Bytecode, BytecodeLength);
	logger::debug(fmt::runtime("Saving shader at index {:x} with {} bytes:\t{:x}"), (std::uintptr_t)Shader, BytecodeLength, (std::uintptr_t)Bytecode);
	ShaderBytecodeMap.emplace(Shader, std::make_pair(std::move(codeCopy), BytecodeLength));
}

const std::pair<std::unique_ptr<uint8_t[]>, size_t>& GetShaderBytecode(void* Shader)
{
	logger::debug(fmt::runtime("Loading shader at index {:x}"), (std::uintptr_t)Shader);
	return ShaderBytecodeMap.at(Shader);
}

template <class ShaderType>
void DumpShader(const REX::BSShader* thisClass, const ShaderType* shader, const std::pair<std::unique_ptr<uint8_t[]>, size_t>& bytecode)
{
	static_assert(std::is_same_v<ShaderType, RE::BSGraphics::VertexShader> || std::is_same_v<ShaderType, RE::BSGraphics::PixelShader>);

	uint8_t* dxbcData = new uint8_t[bytecode.second];
	size_t dxbcLen = bytecode.second;
	memcpy(dxbcData, bytecode.first.get(), bytecode.second);

	constexpr auto shaderExtStr = std::is_same_v<ShaderType, RE::BSGraphics::VertexShader> ? "vs" : "ps";
	constexpr auto shaderTypeStr = std::is_same_v<ShaderType, RE::BSGraphics::VertexShader> ? "vertex" : "pixel";

	std::string dumpDir = std::format("Data\\ShaderDump\\{}\\{:X}.{}.bin", thisClass->m_LoaderType, shader->id, shaderExtStr);
	auto directoryPath = std::format("Data\\ShaderDump\\{}", thisClass->m_LoaderType);
	logger::debug(fmt::runtime("Dumping {} shader {} with id {:x} at {}"), shaderTypeStr, thisClass->m_LoaderType, shader->id, dumpDir);

	if (!std::filesystem::is_directory(directoryPath)) {
		try {
			std::filesystem::create_directories(directoryPath);
		} catch (std::filesystem::filesystem_error const& ex) {
			logger::error("Failed to create folder: {}", ex.what());
		}
	}

	if (FILE* file; fopen_s(&file, dumpDir.c_str(), "wb") == 0) {
		fwrite(dxbcData, 1, dxbcLen, file);
		fclose(file);
	}

	delete[] dxbcData;
}

struct BSShader_LoadShaders
{
	static void thunk(RE::BSShader* shader, std::uintptr_t stream)
	{
		func(shader, stream);

		auto state = globals::state;
		auto shaderCache = globals::shaderCache;
		auto truePBR = globals::truePBR;

		if (shaderCache->IsDiskCache() || shaderCache->IsDump()) {
			if (shaderCache->IsDiskCache()) {
				truePBR->GenerateShaderPermutations(shader);
				// (49d, #2917) Landscape Seams picks its permutations per draw: compile them now, not mid-game.
				EngineFix::GenerateAllShaderPermutations(shader);
			}

			for (const auto& entry : shader->vertexShaders) {
				if (entry->shader && shaderCache->IsDump()) {
					const auto& bytecode = GetShaderBytecode(entry->shader);
					DumpShader((REX::BSShader*)shader, entry, bytecode);
				}
				auto vertexShaderDesriptor = entry->id;
				auto pixelShaderDescriptor = entry->id;
				state->ModifyShaderLookup(*shader, vertexShaderDesriptor, pixelShaderDescriptor);
				shaderCache->GetVertexShader(*shader, vertexShaderDesriptor);
				if (shader->shaderType.get() == RE::BSShader::Type::Grass && globals::features::grassOptimizations.loaded)
					shaderCache->GetVertexShader(*shader, vertexShaderDesriptor | static_cast<uint32_t>(SIE::ShaderCache::GrassShaderFlags::Optimized));
			}
			for (const auto& entry : shader->pixelShaders) {
				if (entry->shader && shaderCache->IsDump()) {
					const auto& bytecode = GetShaderBytecode(entry->shader);
					DumpShader((REX::BSShader*)shader, entry, bytecode);
				}
				auto vertexShaderDesriptor = entry->id;
				auto pixelShaderDescriptor = entry->id;
				state->ModifyShaderLookup(*shader, vertexShaderDesriptor, pixelShaderDescriptor);
				shaderCache->GetPixelShader(*shader, pixelShaderDescriptor);
				state->ModifyShaderLookup(*shader, vertexShaderDesriptor, pixelShaderDescriptor, true);
				shaderCache->GetPixelShader(*shader, pixelShaderDescriptor);
				if (shader->shaderType.get() == RE::BSShader::Type::Grass && globals::features::grassOptimizations.loaded)
					shaderCache->GetPixelShader(*shader, pixelShaderDescriptor | static_cast<uint32_t>(SIE::ShaderCache::GrassShaderFlags::Optimized));
			}
		}
		BSShaderHooks::hk_LoadShaders((REX::BSShader*)shader, stream);
	};
	static inline REL::Relocation<decltype(thunk)> func;
};

bool Hooks::BSShader_BeginTechnique::thunk(RE::BSShader* shader, uint32_t vertexDescriptor, uint32_t pixelDescriptor, bool skipPixelShader)
{
	// (46l) World-render split: BeginTechnique with our shader lookups (measurement only).
	Util::WorldTiming::Scope worldTiming(Util::WorldTiming::Kind::Technique);
	auto state = globals::state;
	auto shaderCache = globals::shaderCache;

	// (47j) "Skip Engine Water Point-Light Highlights" (Light Limit Fix, 47i): the engine's additive water light passes (Water
	// techniques 1-7: SPECULAR with NUM_SPECULAR_LIGHTS 1-7) are not drawn at all (47i drew them with a 0 light loop, adding 0).
	// Technique 0 (the main water pass, NUM_SPECULAR_LIGHTS 0) and Underwater / LOD / Stencil / Simple (8-11) are never skipped.
	// A technique that does not begin is skipped by the engine, as for a missing shader.
	if (shader->shaderType.get() == RE::BSShader::Type::Water && shaderCache->IsEnabled()) {
		const uint32_t technique = (pixelDescriptor >> 11) & 0xF;
		if (technique >= 1 && technique <= 7 && globals::features::lightLimitFix.loaded)  // (47m) permanent
			return false;
	}

	// (49d) Landscape Seams: draw the normal terrain permutation while the seams one is not ready (compiling, failed, shader
	// cache off) or the switch is off. Only the seams bit goes, so the quad keeps its own permutation (upstream #2841).
	constexpr auto landscapeSeamsFlag = static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::LandscapeSeams);
	if ((pixelDescriptor & landscapeSeamsFlag) != 0 && shader->shaderType.get() == RE::BSShader::Type::Lighting) {
		// (49g) The reason is noted (menu readout under the player) and logged once per reason.
		using enum LandscapeSeamsFix::TechniqueDrop;
		auto& seams = LandscapeSeamsFix::GetInstance();
		LandscapeSeamsFix::TechniqueDrop drop = kNone;
		if (!shaderCache->IsEnabled())
			drop = kCacheOff;
		else if (!state->enabledClasses[RE::BSShader::Type::Lighting - 1])
			drop = kLightingOff;
		else if (!seams.IsEnabled())
			drop = kSwitchOff;
		else {
			auto probeVertexDescriptor = vertexDescriptor;
			auto probePixelDescriptor = pixelDescriptor;
			state->ModifyShaderLookup(*shader, probeVertexDescriptor, probePixelDescriptor);
			if (shaderCache->GetVertexShader(*shader, probeVertexDescriptor) == nullptr)
				drop = kVertexShaderMissing;
			else if (shaderCache->GetPixelShader(*shader, probePixelDescriptor) == nullptr)
				drop = kPixelShaderMissing;
		}
		seams.NoteTechnique(drop);
		if (drop != kNone) {
			vertexDescriptor &= ~landscapeSeamsFlag;
			pixelDescriptor &= ~landscapeSeamsFlag;
		}
	}

	state->updateShader = true;
	state->currentShader = shader;

	state->currentVertexDescriptor = vertexDescriptor;
	state->currentPixelDescriptor = pixelDescriptor;

	state->permutationData.VertexShaderDescriptor = vertexDescriptor;
	state->permutationData.PixelShaderDescriptor = pixelDescriptor;

	state->modifiedVertexDescriptor = vertexDescriptor;
	state->modifiedPixelDescriptor = pixelDescriptor;

	state->ModifyShaderLookup(*shader, state->modifiedVertexDescriptor, state->modifiedPixelDescriptor);

	// Only check against non-shader bits
	state->permutationData.PixelShaderDescriptor &= ~state->modifiedPixelDescriptor;

	bool shaderFound = func(shader, vertexDescriptor, pixelDescriptor, skipPixelShader);

	if (!shaderFound && shader->shaderType.get() != RE::BSShader::Type::Effect) {
		RE::BSGraphics::VertexShader* vertexShader = shaderCache->GetVertexShader(*shader, state->modifiedVertexDescriptor);
		RE::BSGraphics::PixelShader* pixelShader = shaderCache->GetPixelShader(*shader, state->modifiedPixelDescriptor);
		if (vertexShader == nullptr || (!skipPixelShader && pixelShader == nullptr)) {
			shaderFound = false;
		} else {
			state->settingCustomShader = true;
			globals::d3d::context->VSSetShader(reinterpret_cast<ID3D11VertexShader*>(vertexShader->shader), NULL, NULL);
			*globals::game::currentVertexShader = vertexShader;
			globals::game::stateUpdateFlags->set(RE::BSGraphics::DIRTY_VERTEX_DESC);
			if (skipPixelShader) {
				pixelShader = nullptr;
			}
			*globals::game::currentPixelShader = pixelShader;
			if (pixelShader)
				globals::d3d::context->PSSetShader(reinterpret_cast<ID3D11PixelShader*>(pixelShader->shader), NULL, NULL);
			state->settingCustomShader = false;
			shaderFound = true;
		}
	}

	state->lastModifiedVertexDescriptor = state->modifiedVertexDescriptor;
	state->lastModifiedPixelDescriptor = state->modifiedPixelDescriptor;

	return shaderFound;
}

namespace EffectExtensions
{
	struct BSEffectShader_SetupGeometry
	{
		static void thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t renderFlags)
		{
			func(shader, pass, renderFlags);

			auto state = globals::state;

			state->permutationData.ExtraShaderDescriptor &= ~static_cast<uint32_t>(State::ExtraShaderDescriptors::EffectShadows);

			if (auto* shaderProperty = static_cast<RE::BSShaderProperty*>(pass->geometry->GetGeometryRuntimeData().properties[1].get())) {
				if (shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kUniformScale)) {
					state->permutationData.ExtraShaderDescriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::EffectShadows);
				}
			}

			// (49g) Linear Lighting's effect constants (Effect.hlsl EffectSceneCB, PS b7) for this draw.
			globals::features::linearLighting.BindEffectScene();
			// (50b) Point Light Shadows in DLSS RR mode: the effect reads the filtered point-light visibility (t40 / t46), not the raw rays.
			globals::features::rayTracing.BindEffectPointVisibility();
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// (49g) PS b7 is Advanced Skin's per-geometry buffer in Lighting shaders (rebound for every Lighting draw while Skin is on). Unbound
	// after each effect draw, so a Lighting draw never reads the effect constants (with Skin off it reads nothing there, as before).
	struct BSEffectShader_RestoreGeometry
	{
		static void thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t renderFlags)
		{
			func(shader, pass, renderFlags);
			globals::features::linearLighting.UnbindEffectScene();
			globals::features::rayTracing.RestoreEffectPointVisibility();  // (50b)
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// (53i) Linear Lighting > Effects "Rain and Snow Follow Scene Light": the same constants for particle draws (Particle.hlsl reads
	// them for precipitation only), unbound again after each draw like the effect hooks above.
	struct BSParticleShader_SetupGeometry
	{
		static void thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t renderFlags)
		{
			func(shader, pass, renderFlags);
			globals::features::linearLighting.BindParticleScene();
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSParticleShader_RestoreGeometry
	{
		static void thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t renderFlags)
		{
			func(shader, pass, renderFlags);
			globals::features::linearLighting.UnbindParticleScene();
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// (53i) Dynamic Cubemaps > Diagnostics "Count Sky Draws for 1 Frame": records each sky draw while armed (one atomic load otherwise).
	struct BSSkyShader_SetupGeometry
	{
		static void thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t renderFlags)
		{
			func(shader, pass, renderFlags);
			if (globals::features::dynamicCubemaps.skyCensusArmed.load(std::memory_order_relaxed))
				globals::features::dynamicCubemaps.OnSkyDraw(shader, pass);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

namespace LightingExtensions
{
	// (batch 19) Grass LOD carries none of the engine's LOD property flags, so the vanilla
	// technique decoder never emits LODOBJECTS/LODOBJECTSHD/LODLANDSCAPE for it and the LOD
	// brightness code in Lighting.hlsl is not compiled into its permutations at all. The class
	// therefore has to be recognised per draw. See State::ExtraShaderDescriptors::IsLODGrass.
	bool IsGrassLODName(std::string_view a_name)
	{
		constexpr std::string_view grasspassthru = "grasspassthru";
		return a_name.size() == grasspassthru.size() &&
		       std::equal(a_name.begin(), a_name.end(), grasspassthru.begin(),
				   [](char a_lhs, char a_rhs) {
					   return static_cast<char>(std::tolower(static_cast<unsigned char>(a_lhs))) == a_rhs;
				   });
	}
	// (44h) The "no user data and back-lit" fallback detection was removed with the
	// "Grass LOD Detection" option: grass LOD is recognised by its shape name only.

	struct BSLightingShader_SetupGeometry
	{
		static void thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t renderFlags)
		{
			func(shader, pass, renderFlags);
			const bool timed = Util::FrameTrace::Active();
			const int64_t t0 = timed ? Util::FrameTrace::Now() : 0;
			const double d0 = timed ? Util::FrameTrace::DriverMsSoFar() : 0.0;
			struct Done
			{
				bool on;
				int64_t t;
				double d;
				~Done()
				{
					if (on)
						Util::FrameTrace::AddOwnSetupGeometry(t, d);
				}
			} done{ timed, t0, d0 };
			if (timed)
				Util::FrameTrace::OnLightingGeometry(pass->geometry);
			// (54a) Upscaling > Advanced: the wind-swayed draw count and Diagnostics > Idle Objects: First-Move Check (main G-buffer pass only).
			if (globals::deferred->deferredPass)
				MotionVectors::OnLightingGeometry(static_cast<RE::BSLightingShader*>(shader)->currentRawTechnique, pass->geometry);

			auto state = globals::state;

			state->permutationData.ExtraShaderDescriptor &= ~(static_cast<uint32_t>(State::ExtraShaderDescriptors::IsTree) |
																static_cast<uint32_t>(State::ExtraShaderDescriptors::IsActorGeometry) |
																static_cast<uint32_t>(State::ExtraShaderDescriptors::IsActorRigid) |
																static_cast<uint32_t>(State::ExtraShaderDescriptors::AdditiveLighting) |
																static_cast<uint32_t>(State::ExtraShaderDescriptors::ActorMasksMark) |
																static_cast<uint32_t>(State::ExtraShaderDescriptors::OwnLayer));

			// (48n, official CS #3062) Additive layers (dest blend ONE) only add light.
			if (auto* alphaProperty = static_cast<const RE::NiAlphaProperty*>(pass->geometry->GetGeometryRuntimeData().properties[RE::BSGeometry::States::kProperty].get());
				alphaProperty && alphaProperty->GetAlphaBlending() && alphaProperty->GetDestBlendMode() == RE::NiAlphaProperty::AlphaFunction::kOne)
				state->permutationData.ExtraShaderDescriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::AdditiveLighting);

			auto userData = pass->geometry->GetUserData();
			if (userData)
				if (auto baseObject = userData->GetBaseObject())
					if (baseObject->As<RE::TESObjectTREE>())
						state->permutationData.ExtraShaderDescriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::IsTree);

			// (batch 39b) Actor geometry for Dynamic Snow: skinned meshes (bodies, worn armour and
			// clothing, also on the first-person arms) and everything else hanging off an actor's
			// 3D (helmets and weapons that are not skinned, quivers, arrows stuck in them).
			// GetUserData walks up to the actor's root node.
			if (pass->geometry->GetGeometryRuntimeData().skinInstance)
				state->permutationData.ExtraShaderDescriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::IsActorGeometry);
			else if (userData && userData->Is(RE::FormType::ActorCharacter))
				// (40e) Rigid gear (shield, weapon, quiver, helmet): its model space is not the actor's.
				state->permutationData.ExtraShaderDescriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::IsActorGeometry) |
				                                                static_cast<uint32_t>(State::ExtraShaderDescriptors::IsActorRigid);

			// (53w) Ray Tracing's actor mark in the G-buffer masks (Hair and Clothing: Works With Characters on Shadow Map).
			if ((state->permutationData.ExtraShaderDescriptor & static_cast<uint32_t>(State::ExtraShaderDescriptors::IsActorGeometry)) && globals::features::rayTracing.ActorMasksMark())
				state->permutationData.ExtraShaderDescriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::ActorMasksMark);

			// (contract S3) A character's own blended and alpha-tested garment, traced as a caster: whose it is, for its own forward fragments.
			if (state->permutationData.ExtraShaderDescriptor & static_cast<uint32_t>(State::ExtraShaderDescriptors::IsActorGeometry))
				state->permutationData.ExtraShaderDescriptor |= globals::features::rayTracing.OwnLayerWord(pass->geometry) << RayTracingOwnLayer::kDescriptorShift;

			state->permutationData.ExtraShaderDescriptor &= ~static_cast<uint32_t>(State::ExtraShaderDescriptors::IsLODGrass);

			if (IsGrassLODName(pass->geometry->name.c_str()))
				state->permutationData.ExtraShaderDescriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::IsLODGrass);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

namespace GrassExtensions
{
	struct BSGrassShaderProperty_ctor
	{
		static RE::BSLightingShaderProperty* thunk(RE::BSLightingShaderProperty* property)
		{
			const uint64_t stackPointer = reinterpret_cast<uint64_t>(_AddressOfReturnAddress());
			const uint64_t lightingPropertyAddress = stackPointer + (REL::Module::IsAE() ? 0x68 : 0x70);
			auto* lightingProperty = *reinterpret_cast<RE::BSLightingShaderProperty**>(lightingPropertyAddress);

			RE::BSLightingShaderProperty* grassProperty = func(property);

			if (lightingProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kEffectLighting)) {
				grassProperty->SetFlags(RE::BSShaderProperty::EShaderPropertyFlag8::kEffectLighting, true);
			}

			return grassProperty;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSGrassShader_SetupGeometry
	{
		static void thunk(RE::BSShader* shader, RE::BSRenderPass* pass, uint32_t renderFlags)
		{
			func(shader, pass, renderFlags);

			auto state = globals::state;

			state->permutationData.ExtraShaderDescriptor &= ~static_cast<uint32_t>(State::ExtraShaderDescriptors::GrassSphereNormal);

			if (auto* shaderProperty = static_cast<RE::BSShaderProperty*>(pass->geometry->GetGeometryRuntimeData().properties[1].get())) {
				if (shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kEffectLighting)) {
					state->permutationData.ExtraShaderDescriptor |= static_cast<uint32_t>(State::ExtraShaderDescriptors::GrassSphereNormal);
				}
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

struct IDXGISwapChain_Present
{
	static HRESULT WINAPI thunk(IDXGISwapChain* This, UINT SyncInterval, UINT Flags)
	{
		// (53m) Present identity guard: the hook sits in a vtable that other swap chains can share (every RenderDoc-wrapped swap chain; every
		// native DXGI swap chain on the native path). Only the game's own swap chain runs our per-frame work: `This` is ours if it is the
		// renderer's window swap chain as it is NOW (read every Present: the pointer the game presents through -- the D3D12 proxy, or its
		// Streamline upgrade, on the proxy path) or the cached globals::d3d::swapChain (ReInit's copy of that same field). A live pointer
		// that differs from the cache (swap chain recreated by the game or a mod) replaces the cache (logged once). Any other swap chain goes
		// straight to the real Present; its first call is logged in every mode (RenderDoc mode also notes a failed foreign Present).
		IDXGISwapChain* liveSwapChain = nullptr;
		if (auto* renderer = globals::game::renderer)
			liveSwapChain = reinterpret_cast<IDXGISwapChain*>(renderer->GetRuntimeData().renderWindows->swapChain);
		IDXGISwapChain* const cachedSwapChain = globals::d3d::swapChain;
		const bool gameSwapChain = This == cachedSwapChain || (liveSwapChain && This == liveSwapChain);
		if (liveSwapChain && liveSwapChain != cachedSwapChain) [[unlikely]] {
			static std::atomic<bool> s_cacheUpdateLogged{ false };
			if (!s_cacheUpdateLogged.exchange(true))
				logger::warn("[Present] The renderer's swap chain changed (0x{:X} -> 0x{:X}); the cached pointer follows it (logged once)",
					reinterpret_cast<uintptr_t>(cachedSwapChain), reinterpret_cast<uintptr_t>(liveSwapChain));
			globals::d3d::swapChain = liveSwapChain;
		}
		if (!gameSwapChain) [[unlikely]] {
			RenderDoc::OnForeignPresent(This, _ReturnAddress());  // logs the first one only (any mode)
			if (!RenderDoc::IsLoaded())
				return func(This, SyncInterval, Flags);
			const HRESULT foreignHr = func(This, SyncInterval, Flags);
			if (FAILED(foreignHr)) {
				ID3D11Device* foreignDevice = nullptr;
				if (FAILED(This->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&foreignDevice))))
					foreignDevice = nullptr;
				RenderDoc::NoteDeviceFailure("Present (a swap chain that is not the game's)", foreignHr, foreignDevice, _ReturnAddress());
				if (foreignDevice)
					foreignDevice->Release();
			}
			return foreignHr;
		}
		auto state = globals::state;
		auto menu = globals::menu;
		state->Reset();
		{
			// (batch 36) ImGui (this overlay, the CS menu) gets its own row in the frame timeline.
			Util::GpuPhaseScope gpuPhase(Util::GpuScope::CsOverlay);
			// (batch 43) Native HDR: ImGui joins the HUD layer when the HUD has its own.
			HDROutput::BeginImGui();
			menu->DrawOverlay();
			HDROutput::EndImGui();
		}
		// (44e) Screenshot of the presented frame (D3D11 swap chain path; the D3D12 path captures after its HDR composite).
		Util::Screenshot::Poll();
		Util::Screenshot::OnD3D11Present(This);
		// Close the GPU frame timeline right before the real Present and open the next one
		// right after it, so its chain spans exactly the frame's own rendering.
		auto* gpuTimeline = Util::GpuPhaseTimeline::GetSingleton();
		gpuTimeline->EndFrame();
		// (batch 36e) Same frame bracket for the denoiser breakdown's timestamps.
		auto* denoiserTimers = Util::DenoiserTimers::GetSingleton();
		denoiserTimers->EndFrame();

		// Time the CPU spends blocked inside Present: waiting on the GPU, on vsync or on a
		// frame-rate limiter. This is the single biggest thing the overlay's "Other" row
		// used to hide, and it is the only place it can be measured - the call below is the
		// real Present. Purely observational, and a no-op unless the overlay's draw-call
		// table is on screen.
		// Frame-spanning GPU timestamps, on the GPU timeline rather than the CPU's. The two
		// markers bracket the real Present, which is what splits the frame into "everything
		// the engine, we and DLSS super resolution submitted" and "the flip, the frame
		// pacing and DLSS-G frame generation". Present is the only per-frame call site that
		// is guaranteed to run exactly once for every presented frame, menus included, and
		// no GpuPassTimers interval is open here, so the marker's disjoint window cannot be
		// nested. Also a no-op unless the overlay's pass table is on screen.
		Util::GpuFrameTimer::GetSingleton()->MarkPresentBegin();
		Util::CpuPassTimers::GetSingleton()->BeginPresentWait();
		const int64_t presentStart = Util::FrameTrace::Now();
		HRESULT retval;
		{
			// (44f) Engine CPU split: the real Present is its own segment.
			Util::EngineTiming::ScopedSeg presentSeg(Util::EngineTiming::Seg::Present);
			retval = func(This, SyncInterval, Flags);
		}
		// (44e) Close this frame's CPU wait split / trace row (measurement only).
		Util::FrameTrace::OnPresentEnd(presentStart, Util::GpuFrameTimer::GetSingleton()->CurrentFrameIndex());
		Util::CpuPassTimers::GetSingleton()->EndPresentWait();
		Util::GpuFrameTimer::GetSingleton()->MarkPresentEnd();
		gpuTimeline->BeginFrame();
		denoiserTimers->BeginFrame();
		// (53m) RenderDoc mode: startup-marker frame count, first failed Present logged with the device-removed reason.
		if (RenderDoc::IsLoaded())
			RenderDoc::OnGamePresent(retval);

		TracyD3D11Collect(state->tracyCtx);

		return retval;
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

decltype(&CreateDXGIFactory) ptrCreateDXGIFactory;

HRESULT WINAPI hk_CreateDXGIFactory(REFIID, void** ppFactory)
{
	return ptrCreateDXGIFactory(__uuidof(IDXGIFactory4), ppFactory);
}

decltype(&D3D11CreateDeviceAndSwapChain) ptrD3D11CreateDeviceAndSwapChain;

HRESULT WINAPI hk_D3D11CreateDeviceAndSwapChain(
	IDXGIAdapter* pAdapter,
	D3D_DRIVER_TYPE DriverType,
	HMODULE Software,
	UINT Flags,
	[[maybe_unused]] const D3D_FEATURE_LEVEL* pFeatureLevels,
	[[maybe_unused]] UINT FeatureLevels,
	UINT SDKVersion,
	DXGI_SWAP_CHAIN_DESC* pSwapChainDesc,
	IDXGISwapChain** ppSwapChain,
	ID3D11Device** ppDevice,
	D3D_FEATURE_LEVEL* pFeatureLevel,
	ID3D11DeviceContext** ppImmediateContext)
{
	DXGI_ADAPTER_DESC adapterDesc;
	pAdapter->GetDesc(&adapterDesc);
	globals::state->SetAdapterDescription(adapterDesc.Description);

	const D3D_FEATURE_LEVEL featureLevel = D3D_FEATURE_LEVEL_11_1;

	auto ret = ptrD3D11CreateDeviceAndSwapChain(pAdapter,
		DriverType,
		Software,
		Flags,
		&featureLevel,
		1,
		SDKVersion,
		pSwapChainDesc,
		ppSwapChain,
		ppDevice,
		pFeatureLevel,
		ppImmediateContext);

	return ret;
}

void Hooks::BSGraphics_SetDirtyStates::thunk(bool isCompute)
{
	func(isCompute);
	// (44e) Our per-draw work, timed without the D3D11 time inside it (measurement only).
	if (Util::FrameTrace::Active()) {
		const int64_t t0 = Util::FrameTrace::Now();
		const double d0 = Util::FrameTrace::DriverMsSoFar();
		globals::state->Draw();
		auto* shader = globals::state->currentShader;
		Util::FrameTrace::AddOwnDrawHook(t0, d0, shader ? static_cast<int>(shader->shaderType.get()) : -1);
	} else {
		globals::state->Draw();
	}
}

struct ID3D11Device_CreateVertexShader
{
	static HRESULT thunk(ID3D11Device* This, const void* pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage* pClassLinkage, ID3D11VertexShader** ppVertexShader)
	{
		HRESULT hr = func(This, pShaderBytecode, BytecodeLength, pClassLinkage, ppVertexShader);

		if (SUCCEEDED(hr))
			RegisterShaderBytecode(*ppVertexShader, pShaderBytecode, BytecodeLength);

		return hr;
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

struct ID3D11Device_CreatePixelShader
{
	static HRESULT STDMETHODCALLTYPE thunk(ID3D11Device* This, const void* pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage* pClassLinkage, ID3D11PixelShader** ppPixelShader)
	{
		HRESULT hr = func(This, pShaderBytecode, BytecodeLength, pClassLinkage, ppPixelShader);

		if (SUCCEEDED(hr))
			RegisterShaderBytecode(*ppPixelShader, pShaderBytecode, BytecodeLength);

		return hr;
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

struct ID3D11Device_CreateSamplerState
{
	static HRESULT STDMETHODCALLTYPE thunk(ID3D11Device* This, D3D11_SAMPLER_DESC* pSamplerDesc, ID3D11SamplerState** ppSamplerState)
	{
		// Limit Anisotropy to 8x for performance
		D3D11_SAMPLER_DESC descCopy = *pSamplerDesc;  // make a copy, pSamplerDesc is supposed to be immutable
		descCopy.MaxAnisotropy = std::min(descCopy.MaxAnisotropy, 8u);
		const HRESULT hr = func(This, &descCopy, ppSamplerState);
		// (53m) RenderDoc mode: null-on-failure, as the Create guards below (the native runtime nulls it already).
		if (FAILED(hr) && RenderDoc::IsLoaded()) [[unlikely]] {
			if (ppSamplerState)
				*ppSamplerState = nullptr;
			RenderDoc::NoteDeviceFailure("CreateSamplerState", hr, This, _ReturnAddress());
		}
		// (batch 39, item 4) Samplers that asked for more than 8x also get an unclamped twin,
		// swapped in at PSSetSamplers while "Anisotropic filtering up to 16x" is on.
		if (SUCCEEDED(hr) && pSamplerDesc && ppSamplerState && *ppSamplerState)
			Batch39Engine::OnSamplerCreated(This, *pSamplerDesc, *ppSamplerState, Create);
		return hr;
	}
	static HRESULT STDMETHODCALLTYPE Create(ID3D11Device* a_device, D3D11_SAMPLER_DESC* a_desc, ID3D11SamplerState** a_out)
	{
		return func(a_device, a_desc, a_out);
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

/// (53k, upstream 15dc9d0de) Nulls the output object on failure like the native runtime; RenderDoc leaves it untouched and the game (or a
/// plugin) uses it unchecked (e.g. zero-triangle skin partitions). (53k) CreateBuffer; (53m) also CreateTexture1D / 2D / 3D and the four view
/// kinds (CreateSamplerState: in its own hook below), and each failure goes to RenderDoc::NoteDeviceFailure (first few logged with the
/// caller, the device-removed reason once). Installed only while renderdoc.dll is in the process, after EngineTiming's Create hooks, so
/// these are the outermost ones and _ReturnAddress() is the real caller.
template <std::size_t Index, class A, class B, class Out>
struct ID3D11Device_NullOnFailure
{
	static HRESULT STDMETHODCALLTYPE thunk(ID3D11Device* This, A a, B b, Out** ppOut)
	{
		const HRESULT hr = func(This, a, b, ppOut);
		if (FAILED(hr)) [[unlikely]] {
			if (ppOut)
				*ppOut = nullptr;
			RenderDoc::NoteDeviceFailure(Name(), hr, This, _ReturnAddress());
		}
		return hr;
	}
	static constexpr const char* Name()
	{
		constexpr const char* kNames[] = { "CreateBuffer", "CreateTexture1D", "CreateTexture2D", "CreateTexture3D", "CreateShaderResourceView",
			"CreateUnorderedAccessView", "CreateRenderTargetView", "CreateDepthStencilView" };
		static_assert(Index >= 3 && Index <= 10);
		return kNames[Index - 3];
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

namespace
{
	/// (53m) RenderDoc mode: the null-on-failure guards above on ID3D11Device vtable slots 3-10 (Create{Buffer, Texture1D/2D/3D,
	/// ShaderResourceView, UnorderedAccessView, RenderTargetView, DepthStencilView}).
	void InstallRenderDocCreateGuards(ID3D11Device* a_device)
	{
		stl::detour_vfunc<3, ID3D11Device_NullOnFailure<3, const D3D11_BUFFER_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Buffer>>(a_device);
		stl::detour_vfunc<4, ID3D11Device_NullOnFailure<4, const D3D11_TEXTURE1D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture1D>>(a_device);
		stl::detour_vfunc<5, ID3D11Device_NullOnFailure<5, const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D>>(a_device);
		stl::detour_vfunc<6, ID3D11Device_NullOnFailure<6, const D3D11_TEXTURE3D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture3D>>(a_device);
		stl::detour_vfunc<7, ID3D11Device_NullOnFailure<7, ID3D11Resource*, const D3D11_SHADER_RESOURCE_VIEW_DESC*, ID3D11ShaderResourceView>>(a_device);
		stl::detour_vfunc<8, ID3D11Device_NullOnFailure<8, ID3D11Resource*, const D3D11_UNORDERED_ACCESS_VIEW_DESC*, ID3D11UnorderedAccessView>>(a_device);
		stl::detour_vfunc<9, ID3D11Device_NullOnFailure<9, ID3D11Resource*, const D3D11_RENDER_TARGET_VIEW_DESC*, ID3D11RenderTargetView>>(a_device);
		stl::detour_vfunc<10, ID3D11Device_NullOnFailure<10, ID3D11Resource*, const D3D11_DEPTH_STENCIL_VIEW_DESC*, ID3D11DepthStencilView>>(a_device);
	}
}

struct BSShaderRenderTargets_Create
{
	/**
	 * @brief Calls the original render target creation function and reinitializes global rendering state.
	 *
	 * Invokes the original function, then reinitializes global state and performs necessary setup for rendering targets.
	 */
	static void thunk()
	{
		func();
		globals::ReInit();
		globals::state->Setup();
		// (54o) The game start's compile work goes into the ShaderCache's compile queue here (the one queue: its compile threads, its counts,
		// its "Compiling Shaders" bar), on the render thread, before the main menu: every utility shader variant the settings can reach
		// (PrecompileAllVariants), NRD's shader objects and the ray tracer's root signatures and pipeline states, alongside the engine shaders. The game start (kDataLoaded) waits for all of it.
		static bool queued = false;
		if (!queued) {
			queued = true;
			// The ray tracer's creations: counted (Util::RuntimeCompile) and run as tasks of the queue (the backend has no threads of its own here).
			RayTracingRT::Backend::psoHook = [](int a_kind, const char* a_name, double a_ms, bool a_background, bool a_diagnostic) {
				Util::RuntimeCompile::Note(a_kind == 1 ? Util::RuntimeCompile::Kind::kD3D12RootSig : Util::RuntimeCompile::Kind::kD3D12Pso,
					std::format("ray tracing {}", a_name ? a_name : ""), a_ms, a_diagnostic, a_background);
			};
			RayTracingRT::Backend::psoSubmit = [](double a_costMs, const char* a_name, std::function<void()> a_run) {
				globals::shaderCache->SubmitWork(SIE::ShaderCompilationTask::Kind::RayTracing, std::format("ray tracing {}", a_name ? a_name : ""), a_costMs,
					[run = std::move(a_run)]() { run(); return true; });
			};
			RayTracingRT::Backend::psoRunNow = [](const char* a_name, std::function<void()> a_run) {
				globals::shaderCache->RunWork(SIE::ShaderCompilationTask::Kind::RayTracing, std::format("ray tracing {}", a_name ? a_name : ""),
					[&a_run]() { a_run(); return true; });
			};
			logger::info("[Precompile] Game start: queueing every utility shader variant and the ray tracer's start (thread {})", GetCurrentThreadId());
			// Every utility-shader variant the settings, the upscaler / render-size modes and the debug views can reach (made objects for the
			// session: a settings change takes one, nothing compiles on its frame).
			{
				const auto v0 = std::chrono::steady_clock::now();
				if (globals::deferred)
					globals::deferred->PrecompileAllVariants();
				for (auto* feature : Feature::GetFeatureList())
					if (feature && feature->loaded)
						feature->PrecompileAllVariants();
				Util::PrecompileShaderVariant(L"Data\\Shaders\\ReflectionCensusCS.hlsl", std::vector<std::pair<const char*, const char*>>{}, "cs_5_0");  // F12's census
				const auto [variantsMade, variantsQueued] = Util::ShaderObjectCounts();
				logger::info("[Precompile] Game start: {} utility shader variants queued ({} made already), {:.0f} ms", variantsQueued, variantsMade,
					std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - v0).count());
			}
			// NRD's shader objects (D3D11, from NRD's DXBC) for every denoiser the settings can select: SSRT's REBLUR pair, ray tracing's SIGMA.
			if (globals::features::screenSpaceRayTracing.loaded) {
				NRDReblurIntegration::Precompile(nrd::Denoiser::REBLUR_DIFFUSE, "REBLUR diffuse");
				NRDReblurIntegration::Precompile(nrd::Denoiser::REBLUR_SPECULAR, "REBLUR specular");
			}
			if (globals::features::rayTracing.loaded)
				NRDReblurIntegration::Precompile(nrd::Denoiser::SIGMA_SHADOW, "SIGMA");
			if (globals::features::rayTracing.loaded)
				globals::features::rayTracing.StartBackendEarly("the game start");
		}
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

struct BSInputDeviceManager_PollInputDevices
{
	static void thunk(RE::BSTEventSource<RE::InputEvent*>* a_dispatcher, RE::InputEvent* const* a_events)
	{
		bool blockedDevice = true;

		auto menu = globals::menu;

		if (a_events) {
			menu->ProcessInputEvents(a_events);

			if (*a_events) {
				if (auto device = (*a_events)->GetDevice()) {
					if (globals::game::isVR) {
						// In VR, block mouse/keyboard input when menu is open (like Flatrim)
						// Allow gamepad input to pass through
						// Also handle VR controller devices based on OpenVR compatibility
						bool isVRController = ((device == RE::INPUT_DEVICES::INPUT_DEVICE::kVivePrimary) ||
											   (device == RE::INPUT_DEVICES::INPUT_DEVICE::kViveSecondary) ||
											   (device == RE::INPUT_DEVICES::INPUT_DEVICE::kOculusPrimary) ||
											   (device == RE::INPUT_DEVICES::INPUT_DEVICE::kOculusSecondary) ||
											   (device == RE::INPUT_DEVICES::INPUT_DEVICE::kWMRPrimary) ||
											   (device == RE::INPUT_DEVICES::INPUT_DEVICE::kWMRSecondary));

						// Allow gamepad input to pass through always
						if (device == RE::INPUT_DEVICES::INPUT_DEVICE::kGamepad) {
							blockedDevice = false;
						}
						// For VR controllers, only block if OpenVR is compatible
						else if (isVRController) {
							blockedDevice = globals::features::vr.IsOpenVRCompatible();
						}
						// For mouse/keyboard and other devices, block them (like Flatrim)
						else {
							blockedDevice = true;
						}
					} else {
						// Block all devices except gamepad when menu is open
						blockedDevice = (device != RE::INPUT_DEVICES::INPUT_DEVICE::kGamepad);
					}
				}
			}
		}

		if (blockedDevice && menu->ShouldSwallowInput()) {  //the menu is open, eat all keypresses
			constexpr RE::InputEvent* const dummy[] = { nullptr };
			func(a_dispatcher, dummy);
			return;
		}

		// (41a) The A/B Compare key (default F9, which is Skyrim's Quickload) is CS's alone: its
		// keyboard events are unlinked for this dispatch only and relinked straight after, so the
		// engine's own event list is left exactly as it was.
		if (a_events && *a_events) {
			struct Cut
			{
				RE::InputEvent* prev;
				RE::InputEvent* event;
			};
			std::array<Cut, 16> cuts{};
			size_t cutCount = 0;
			RE::InputEvent* head = *a_events;
			RE::InputEvent* prev = nullptr;
			for (RE::InputEvent* ev = head; ev;) {
				RE::InputEvent* next = ev->next;
				const bool isAbKey = cutCount < cuts.size() &&
				                     ev->GetEventType() == RE::INPUT_EVENT_TYPE::kButton &&
				                     ev->GetDevice() == RE::INPUT_DEVICE::kKeyboard &&
				                     ABCompare::ShouldBlockKeyFromGame(static_cast<RE::ButtonEvent*>(ev)->GetIDCode());
				if (isAbKey) {
					if (prev)
						prev->next = next;
					else
						head = next;
					cuts[cutCount++] = { prev, ev };
				} else {
					prev = ev;
				}
				ev = next;
			}
			if (cutCount > 0) {
				RE::InputEvent* const filtered[] = { head };
				func(a_dispatcher, filtered);
				for (size_t i = cutCount; i-- > 0;) {
					if (cuts[i].prev)
						cuts[i].prev->next = cuts[i].event;
				}
				return;
			}
		}

		func(a_dispatcher, a_events);
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

namespace Hooks
{
	struct BSGraphics_Renderer_Init_InitD3D
	{
		static void thunk()
		{
			logger::info("Calling original Init3D");

			func();

			logger::info("Accessing render device information");
			globals::ReInit();

			logger::info("Detouring virtual function tables");
			stl::detour_vfunc<8, IDXGISwapChain_Present>(globals::d3d::swapChain);

			auto shaderCache = globals::shaderCache;
			if (shaderCache->IsDump()) {
				stl::detour_vfunc<12, ID3D11Device_CreateVertexShader>(globals::d3d::device);
				stl::detour_vfunc<15, ID3D11Device_CreatePixelShader>(globals::d3d::device);
			}

			stl::detour_vfunc<23, ID3D11Device_CreateSamplerState>(globals::d3d::device);
			// (44f) Device Create* timing for the frame trace (measurement only).
			Util::EngineTiming::InstallDeviceHooks(globals::d3d::device);
			// (53k) RenderDoc mode: CreateBuffer's out-pointer nulled on failure (upstream's crash fix). (53m) Also the textures and views,
			// installed after EngineTiming's hooks (outermost: they see the real caller).
			if (RenderDoc::IsLoaded()) {
				InstallRenderDocCreateGuards(globals::d3d::device);
				logger::info("[RenderDoc] Create failure guards installed (CreateBuffer, CreateTexture1D/2D/3D, the four view kinds; "
							 "CreateSamplerState in its own hook); the Present identity guard skips swap chains that are not the game's");
			}

			globals::InstallD3DHooks(globals::d3d::context);
			Util::FrameTrace::InstallContextHooks(globals::d3d::context);
			Batch39Engine::InstallContextHooks(globals::d3d::context);
			// (46l) World-render split: outermost wrappers and probes, after every other hook (measurement only).
			Util::WorldTiming::InstallOuter();

			globals::menu->Init();
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct WndProcHandler_Hook
	{
		static LRESULT thunk(HWND a_hwnd, UINT a_msg, WPARAM a_wParam, LPARAM a_lParam)
		{
			auto menu = globals::menu;
			if ((a_msg == WM_KILLFOCUS || a_msg == WM_SETFOCUS) && menu->initialized) {
				menu->focusChanged = true;
			}
			// (44d) With Alt let through to Windows (Overlay Hotkeys), a tapped Alt or Alt+letter would
			// enter the window's keyboard-menu mode; vanilla never saw these keys, so drop that command.
			if (a_msg == WM_SYSCOMMAND && (a_wParam & 0xFFF0) == SC_KEYMENU && WndProcPseudoHandleFix::BlockKeyMenu()) {
				return 0;
			}
			return func(a_hwnd, a_msg, a_wParam, a_lParam);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct RegisterClassA_Hook
	{
		static ATOM thunk(WNDCLASSA* a_wndClass)
		{
			WndProcHandler_Hook::func = reinterpret_cast<uintptr_t>(a_wndClass->lpfnWndProc);
			a_wndClass->lpfnWndProc = &WndProcHandler_Hook::thunk;

			return func(a_wndClass);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CreateRenderTarget_Main
	{
		static void thunk(RE::BSGraphics::Renderer* This, RE::RENDER_TARGETS::RENDER_TARGET a_target, RE::BSGraphics::RenderTargetProperties* a_properties)
		{
			globals::state->ModifyRenderTarget(a_target, a_properties);
			func(This, a_target, a_properties);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CreateRenderTarget_Normals
	{
		static void thunk(RE::BSGraphics::Renderer* This, RE::RENDER_TARGETS::RENDER_TARGET a_target, RE::BSGraphics::RenderTargetProperties* a_properties)
		{
			globals::state->ModifyRenderTarget(a_target, a_properties);
			func(This, a_target, a_properties);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CreateRenderTarget_NormalsSwap
	{
		static void thunk(RE::BSGraphics::Renderer* This, RE::RENDER_TARGETS::RENDER_TARGET a_target, RE::BSGraphics::RenderTargetProperties* a_properties)
		{
			globals::state->ModifyRenderTarget(a_target, a_properties);
			func(This, a_target, a_properties);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CreateRenderTarget_MotionVectors
	{
		static void thunk(RE::BSGraphics::Renderer* This, RE::RENDER_TARGETS::RENDER_TARGET a_target, RE::BSGraphics::RenderTargetProperties* a_properties)
		{
			globals::state->ModifyRenderTarget(a_target, a_properties);
			func(This, a_target, a_properties);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CreateRenderTarget_RefractionNormals
	{
		static void thunk(RE::BSGraphics::Renderer* This, RE::RENDER_TARGETS::RENDER_TARGET a_target, RE::BSGraphics::RenderTargetProperties* a_properties)
		{
			auto properties = *a_properties;
			properties.copyable = true;
			func(This, a_target, &properties);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CreateRenderTarget_UnderwaterMask
	{
		static void thunk(RE::BSGraphics::Renderer* This, RE::RENDER_TARGETS::RENDER_TARGET a_target, RE::BSGraphics::RenderTargetProperties* a_properties)
		{
			auto properties = *a_properties;
			properties.copyable = true;
			func(This, a_target, &properties);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSShader__BeginTechnique_SetVertexShader
	{
		static void thunk(RE::BSGraphics::Renderer*, RE::BSGraphics::VertexShader* a_vertexShader)
		{
			auto state = globals::state;
			auto shaderCache = globals::shaderCache;

			if (!state->settingCustomShader) {
				if (shaderCache->IsEnabled()) {
					auto currentShader = state->currentShader;
					auto type = currentShader->shaderType.get();
					if (type > 0 && type < RE::BSShader::Type::Total) {
						if (state->enabledClasses[type - 1]) {
							RE::BSGraphics::VertexShader* vertexShader = shaderCache->GetVertexShader(*currentShader, state->modifiedVertexDescriptor);
							if (vertexShader) {
								globals::d3d::context->VSSetShader(reinterpret_cast<ID3D11VertexShader*>(vertexShader->shader), NULL, NULL);
								*globals::game::currentVertexShader = a_vertexShader;
								globals::game::stateUpdateFlags->set(RE::BSGraphics::DIRTY_VERTEX_DESC);
								return;
							}
						}
					}
				}
			}

			globals::game::stateUpdateFlags->set(RE::BSGraphics::DIRTY_VERTEX_DESC);

			*globals::game::currentVertexShader = a_vertexShader;
			globals::d3d::context->VSSetShader(reinterpret_cast<ID3D11VertexShader*>(a_vertexShader->shader), NULL, NULL);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSShader__BeginTechnique_SetPixelShader
	{
		static void thunk(RE::BSGraphics::Renderer*, RE::BSGraphics::PixelShader* a_pixelShader)
		{
			auto state = globals::state;
			auto shaderCache = globals::shaderCache;

			if (!state->settingCustomShader) {
				if (shaderCache->IsEnabled()) {
					auto currentShader = state->currentShader;
					auto type = currentShader->shaderType.get();
					if (type > 0 && type < RE::BSShader::Type::Total) {
						if (state->enabledClasses[type - 1]) {
							RE::BSGraphics::PixelShader* pixelShader = shaderCache->GetPixelShader(*currentShader, state->modifiedPixelDescriptor);
							if (pixelShader) {
								globals::d3d::context->PSSetShader(reinterpret_cast<ID3D11PixelShader*>(pixelShader->shader), NULL, NULL);
								*globals::game::currentPixelShader = a_pixelShader;
								return;
							}
						}
					}
				}
			}

			*globals::game::currentPixelShader = a_pixelShader;

			if (a_pixelShader)
				globals::d3d::context->PSSetShader(reinterpret_cast<ID3D11PixelShader*>(a_pixelShader->shader), NULL, NULL);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CreateDepthStencil_PrecipitationMask
	{
		static void thunk(RE::BSGraphics::Renderer* This, uint32_t a_target, RE::BSGraphics::DepthStencilTargetProperties* a_properties)
		{
			a_properties->use16BitsDepth = true;
			a_properties->stencil = false;
			func(This, a_target, a_properties);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CreateCubemapRenderTarget_Reflections
	{
		static void thunk(RE::BSGraphics::Renderer* This, uint32_t a_target, RE::BSGraphics::CubeMapRenderTargetProperties* a_properties)
		{
			a_properties->height = 128;
			a_properties->width = 128;
			func(This, a_target, a_properties);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct CreateDepthStencil_Reflections
	{
		static void thunk(RE::BSGraphics::Renderer* This, uint32_t a_target, RE::BSGraphics::DepthStencilTargetProperties* a_properties)
		{
			a_properties->height = 128;
			a_properties->width = 128;
			func(This, a_target, a_properties);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// Sky Reflection Fix
	struct TESWaterReflections_Update_Actor_GetLOSPosition
	{
		static RE::NiPoint3* thunk(RE::PlayerCharacter* a_player, RE::NiPoint3* a_target, int unk1, float unk2)
		{
			auto ret = func(a_player, a_target, unk1, unk2);

			// (54q-cloudfix4, contract "云影拍摄点") The ONE place the reflection cube's capture point is decided (the water's reflections
			// and Cloud Shadows' exterior reflection both update through TESWaterReflections::UpdateActor and come here). The cube is a
			// picture of the sky dome, and the clouds are attached to the dome: with the full sky showing it is captured from the dome's
			// centre (sky->root), so every face shows the clouds from the same point of the dome whichever frame draws it. Without a full
			// sky (interiors, no sky root) the camera's eye, as before (world camera; off: the camera node).
			auto camera = RE::PlayerCamera::GetSingleton();
			const auto worldCamera = UpscalingCamera::GetWorldCamera();
			const RE::NiPoint3 eye = worldCamera.singleSource ? worldCamera.eyePosition : camera->cameraRoot->world.translate;
			const auto sky = globals::game::sky;
			const bool haveDome = sky && sky->root;
			const bool fromDome = haveDome && sky->mode.get() == RE::Sky::Mode::kFull;
			const RE::NiPoint3 dome = haveDome ? sky->root->world.translate : eye;
			const RE::NiPoint3 position = fromDome ? dome : eye;
			globals::features::cloudShadows.DiagNoteCaptureOrigin(eye, dome, haveDome, position, fromDome);  // observation only
			ret->x = position.x;
			ret->y = position.y;
			ret->z = position.z;

			return ret;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct TESObjectLAND_SetupMaterial
	{
		static bool thunk(RE::TESObjectLAND* land)
		{
			bool vanillaResult = func(land);

			// setup material for PBR
			auto TruePBRSingleton = globals::truePBR;
			if (TruePBRSingleton->TESObjectLAND_SetupMaterial(land)) {
				// if PBR, we are done
				// (49d) Landscape Seams: copy the quads' weights; the blending is built on its own worker thread.
				LandscapeSeamsFix::GetInstance().OnLandSetup(land, true);
				return true;
			}

			// setup material for terrain helper
			auto& terrainHelper = globals::features::terrainHelper;
			if (vanillaResult && terrainHelper.loaded) {
				terrainHelper.TESObjectLAND_SetupMaterial(land);
			}

			if (vanillaResult)
				LandscapeSeamsFix::GetInstance().OnLandSetup(land, false);  // (49d)

			return vanillaResult;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSLightingShader_SetupMaterial
	{
		static void thunk(RE::BSLightingShader* shader, RE::BSLightingShaderMaterialBase const* material)
		{
			// setup material for PBR
			auto TruePBRSingleton = globals::truePBR;
			if (TruePBRSingleton->BSLightingShader_SetupMaterial(shader, material)) {
				// if PBR, we are done
				return;
			}

			// vanilla
			func(shader, material);

			// terrain helper
			auto& terrainHelper = globals::features::terrainHelper;
			if (terrainHelper.loaded) {
				terrainHelper.BSLightingShader_SetupMaterial(material);
			}

			// advanced skin
			auto& skin = globals::features::skin;
			if (skin.loaded && skin.settings.EnableSkin) {
				skin.BSLightingShader_SetupMaterial(material);
			}
		};
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct Main_Update
	{
		static void thunk(RE::Main* a_this, float a2)
		{
			auto& upscaling = globals::features::upscaling;
			auto& streamline = upscaling.streamline;
			// No longer gated on the frame-generation backend. Reflex is loaded for every
			// non-VR session now, and its sleep is where latency is actually removed -- it is
			// the point the frame is paced from, before input is sampled, which is also the
			// only place a frame cap can be imposed without adding queue latency behind it.
			const bool useStreamlineFrameTiming = streamline.reflexFunctionsReady && streamline.pclFunctionsReady;
			const bool frameTimingStarted = useStreamlineFrameTiming && streamline.BeginFrameToken();
			{
				// (45m) GPU-aware frame-start pacing, at the same point as the Reflex sleep (before input
				// is sampled). Reflex cannot see the D3D11 work, so on its own it never sleeps here.
				const bool timed = Util::FrameTrace::Active();
				const int64_t t0 = timed ? Util::FrameTrace::Now() : 0;
				Util::EngineTiming::ScopedSeg sleepSeg(Util::EngineTiming::Seg::Sleep);
				Util::LatencyPacer::Options pacer;
				pacer.enabled = upscaling.IsLatencyPacerEnabled();
				pacer.marginMs = upscaling.settings.reflexPacerMarginMs;
				// (46p) Precompile Lazy Shaders (always, 47m): once, on the first main-menu or loading-screen frame (the main thread,
				// before this frame renders): the deferred composite variants, screen-space shadows' edge pass, ray tracing's D3D11 passes.
				// (54o) One precompile for every feature (Feature::PrecompileLazy), counted by Util::RuntimeCompile as precompile work. Every compile
				// is a task of the ShaderCache's compile queue with one waiting rule: the game start waited for it (kDataLoaded) unless the skip key
				// was pressed; a main-menu frame never waits (the getters run on a later one), and a loading screen waits for what is left unless the
				// skip key was pressed (then the old fallbacks: async engine shaders, ray tracing when ready). Again once per loading screen.
				static bool precompiled = false;
				static bool loadingSeen = false;
				if (auto* ui = globals::game::ui) {
					const bool mainMenu = ui->IsMenuOpen(RE::MainMenu::MENU_NAME);
					const bool loadingMenu = ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME);
					if ((mainMenu || loadingMenu) && globals::features::rayTracing.loaded)
						globals::features::rayTracing.StartBackendEarly(mainMenu ? "the main menu" : "a loading screen");  // not started at the game start
					const bool loadingEdge = loadingMenu && !loadingSeen;
					loadingSeen = loadingMenu;
					const bool firstRun = !precompiled && (mainMenu || loadingMenu);
					if (firstRun || (precompiled && loadingEdge)) {
						bool run = true;
						if (globals::shaderCache->IsCompiling()) {
							if (loadingMenu) {
								const double waited = globals::shaderCache->WaitForCompilation("Loading screen");
								if (waited > 0.0)
									Util::RuntimeCompile::NotePsoWait(waited, "the shader compile queue (loading screen)");
							} else if (globals::shaderCache->backgroundCompilation) {
								run = false;  // a later main-menu frame (only after the skip key: the game start waited otherwise)
							}
						}
						if (run) {
							precompiled = true;
							Util::RuntimeCompile::PrewarmGuard prewarm;
							LARGE_INTEGER q0, q1, qf;
							QueryPerformanceCounter(&q0);
							try {
								if (globals::deferred)
									globals::deferred->PrecompileLazyShaders();
								if (globals::features::screenSpaceShadows.loaded)
									globals::features::screenSpaceShadows.GetComputeEdgeSmooth();
								if (firstRun && globals::features::rayTracing.loaded)
									globals::features::rayTracing.PrecompileShaders();  // the loading screens run its own top-up
								// TruePBR glints: the noise texture and its generator (state saved and restored), made before the first world prepass.
								if (globals::truePBR && !globals::truePBR->glintsNoiseTexture)
									globals::truePBR->SetupGlintsTexture();
								for (auto* feature : Feature::GetFeatureList()) {
									if (feature && feature->loaded) {
										try {
											feature->PrecompileLazy();
										} catch (const std::exception& e) {
											logger::warn("[Precompile] {}: {}", feature->GetName(), e.what());
										}
									}
								}
							} catch (const std::exception& e) {
								logger::warn("[Precompile] {}", e.what());
							}
							QueryPerformanceCounter(&q1);
							QueryPerformanceFrequency(&qf);
							const auto [objectsMade, objectsQueued] = Util::ShaderObjectCounts();
							logger::info("[Precompile] (46p) Lazy shaders prepared in {:.1f} ms ({}; utility shader objects: {} made of {} queued)",
								static_cast<double>(q1.QuadPart - q0.QuadPart) * 1000.0 / static_cast<double>(qf.QuadPart), firstRun ? (mainMenu ? "main menu" : "loading screen") : "loading-screen top-up",
								objectsMade, objectsQueued);
						}
					}
				}
				if (auto* ui = globals::game::ui)  // (46o) the pacer starts over when these end
					pacer.paused = ui->GameIsPaused() || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME) || ui->IsMenuOpen(RE::MapMenu::MENU_NAME);
				Util::LatencyPacer::PaceFrameStart(pacer);
				if (timed)
					Util::FrameTrace::OnPacerSleep(t0);
			}
			if (frameTimingStarted) {
				// Before the sleep, so a mode or cap changed in the menu takes effect on the
				// very frame it is paced by rather than one frame late.
				upscaling.ApplyReflexSettings();
				{
					const bool timed = Util::FrameTrace::Active();
					const int64_t t0 = timed ? Util::FrameTrace::Now() : 0;
					Util::EngineTiming::ScopedSeg sleepSeg(Util::EngineTiming::Seg::Sleep);
					streamline.lastReflexSleepOk = streamline.ReflexSleep();
					if (timed)
						Util::FrameTrace::OnReflexSleep(t0);
				}
				streamline.SetPCLMarker(sl::PCLMarker::eSimulationStart);
			}
			Util::LatencyPacer::OnSimulationStart();
			Util::FrameTrace::OnSimStart();
			// (44f) Engine CPU split; also arms the (44f, A) Reflex markers at the render call.
			Util::EngineTiming::OnUpdateBegin(frameTimingStarted);

			func(a_this, a2);

			Util::EngineTiming::OnUpdateEnd();
			// (44f, A) With "Reflex Markers at Render Start" SIMULATION_END already went out when the
			// engine started rendering. Otherwise (switch off, or no render this update) the 44e place.
			if (frameTimingStarted && !Util::EngineTiming::RenderStartMarked()) {
				streamline.SetPCLMarker(sl::PCLMarker::eSimulationEnd);
			}
#ifdef TRACY_ENABLE
			FrameMark;
#endif
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	namespace CSShadersSupport
	{
		RE::BSImagespaceShader* CurrentlyDispatchedShader = nullptr;
		RE::BSComputeShader* CurrentlyDispatchedComputeShader = nullptr;
		uint32_t CurrentComputeShaderTechniqueId = 0;

		struct BSImagespaceShader_DispatchComputeShader
		{
			static void thunk(RE::BSImagespaceShader* shader, uint32_t threadGroupCountX, uint32_t threadGroupCountY, uint32_t threadGroupCountZ)
			{
				CurrentlyDispatchedShader = shader;
				func(shader, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
				CurrentlyDispatchedShader = nullptr;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSComputeShader_Dispatch
		{
			static void thunk(RE::BSComputeShader* shader, uint32_t techniqueId, uint32_t threadGroupCountX, uint32_t threadGroupCountY, uint32_t threadGroupCountZ)
			{
				CurrentlyDispatchedComputeShader = shader;
				CurrentComputeShaderTechniqueId = techniqueId;
				func(shader, techniqueId, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
				CurrentlyDispatchedComputeShader = nullptr;
				CurrentComputeShaderTechniqueId = 0;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Renderer_DispatchCSShader
		{
			static void thunk(RE::BSGraphics::Renderer* renderer, RE::BSGraphics::ComputeShader* shader, uint32_t threadGroupCountX, uint32_t threadGroupCountY, uint32_t threadGroupCountZ)
			{
				auto state = globals::state;
				auto shaderCache = globals::shaderCache;
				auto& vl = globals::features::volumetricLighting;

				// Volumetric lighting has no C++ dispatch site of its own - the engine
				// issues its four passes through this thunk. Time them here so the overlay
				// can show one accumulated Volumetric Lighting row.
				bool timeVolumetricLighting = false;

				if (state->enabledClasses[RE::BSShader::Type::ImageSpace]) {
					RE::BSImagespaceShader* isShader = CurrentlyDispatchedShader;
					uint32_t techniqueId = CurrentComputeShaderTechniqueId;
					if (vl.loaded) {
						if (CurrentlyDispatchedShader == nullptr) {
							techniqueId = 0;
							if (CurrentlyDispatchedComputeShader->name == "ISVolumetricLightingGenerateCS"sv) {
								isShader = vl.GetOrCreateGenerateCS(CurrentlyDispatchedComputeShader);
								// (batch 37b) cloud/terrain occlusion inputs
								vl.BindWorldShadowResources();
								timeVolumetricLighting = true;
							} else if (CurrentlyDispatchedComputeShader->name == "ISVolumetricLightingRaymarchCS"sv) {
								isShader = vl.GetOrCreateRaymarchCS(CurrentlyDispatchedComputeShader);
								timeVolumetricLighting = true;
							}
						} else if (CurrentlyDispatchedComputeShader->name == "ISVolumetricLightingBlurHCS"sv) {
							techniqueId = 0;
							isShader = vl.GetOrCreateBlurHCS(CurrentlyDispatchedComputeShader);
							vl.SetDimensionsCB();
							vl.SetGroupCountsHCS(threadGroupCountX);
							timeVolumetricLighting = true;
						} else if (CurrentlyDispatchedComputeShader->name == "ISVolumetricLightingBlurVCS"sv) {
							techniqueId = 0;
							isShader = vl.GetOrCreateBlurVCS(CurrentlyDispatchedComputeShader);
							vl.SetDimensionsCB();
							vl.SetGroupCountsVCS(threadGroupCountY);
							timeVolumetricLighting = true;
						}
					}
					if (isShader != nullptr) {
						if (auto* computeShader = shaderCache->GetComputeShader(*isShader, techniqueId)) {
							shader = computeShader;
						}
					}
				}
				if (timeVolumetricLighting)
					Util::GpuPassTimers::GetSingleton()->Begin(Util::GpuBucket::VolumetricLighting);
				func(renderer, shader, threadGroupCountX, threadGroupCountY, threadGroupCountZ);
				if (timeVolumetricLighting)
					Util::GpuPassTimers::GetSingleton()->End(Util::GpuBucket::VolumetricLighting);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void PatchMemory(uintptr_t Address, const uint8_t* Data, size_t Size)
	{
		DWORD d = 0;
		VirtualProtect(reinterpret_cast<LPVOID>(Address), Size, PAGE_EXECUTE_READWRITE, &d);

		for (uintptr_t i = Address; i < (Address + Size); i++) {
			*reinterpret_cast<volatile uint8_t*>(i) = *Data++;
		}

		VirtualProtect(reinterpret_cast<LPVOID>(Address), Size, d, &d);
		FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPVOID>(Address), Size);
	}

	void PatchMemory(uintptr_t Address, std::initializer_list<uint8_t> Data)
	{
		PatchMemory(Address, Data.begin(), Data.size());
	}

	struct BSLightingShader_SetupGeometry_GeometrySetupConstantPointLights
	{
		static void thunk(RE::BSGraphics::PixelShader* PixelShader, RE::BSRenderPass* Pass, DirectX::XMMATRIX& Transform, uint32_t LightCount, uint32_t ShadowLightCount, float WorldScale, uint32_t)
		{
			if (globals::features::lightLimitFix.loaded)
				globals::features::lightLimitFix.BSLightingShader_SetupGeometry_GeometrySetupConstantPointLights(Pass);
			else
				func(PixelShader, Pass, Transform, LightCount, ShadowLightCount, WorldScale, 0);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSImageSpace_Init_IBLF
	{
		static void thunk(char* a1,
			void* a2,
			void* a3,
			void* a4,
			void* a5,
			void* a6,
			void* a7)
		{
			auto enableIBLF = (float*)(REL::RelocationID(513510, 391362).address());
			*enableIBLF = false;

			func(a1, a2, a3, a4, a5, a6, a7);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/**
	 * @brief Installs hooks, detours, and memory patches for graphics, input, and rendering subsystems.
	 *
	 * Sets up function hooks and virtual method overrides for shader management, input polling, rendering pipeline stages, compute shader dispatch, material setup, batch rendering, and window procedure handling. Applies memory patches to adjust render pass cache sizes and offsets. Installs additional update hooks for frame timing and Reflex marker integration when not in VR mode.
	 */
	void Install()
	{
		if (!REL::Module::IsVR()) {
			logger::info("Hooking BSImageSpace::Init::IBLF");
			stl::detour_thunk<BSImageSpace_Init_IBLF>(REL::RelocationID(100480, 107198));
		}

		logger::info("Hooking BSInputDeviceManager::PollInputDevices");
		stl::write_thunk_call<BSInputDeviceManager_PollInputDevices>(REL::RelocationID(67315, 68617).address() + REL::Relocate(0x7B, 0x7B, 0x81));

		logger::info("Hooking BSShader::LoadShaders");
		stl::detour_thunk<BSShader_LoadShaders>(REL::RelocationID(101339, 108326));

		logger::info("Hooking BSShader::BeginTechnique");
		stl::detour_thunk<BSShader_BeginTechnique>(REL::RelocationID(101341, 108328));

		stl::write_thunk_call<BSShader__BeginTechnique_SetVertexShader>(REL::RelocationID(101341, 108328).address() + REL::Relocate(0xC3, 0xD5));
		stl::write_thunk_call<BSShader__BeginTechnique_SetPixelShader>(REL::RelocationID(101341, 108328).address() + REL::Relocate(0xD7, 0xEB));

		logger::info("Hooking BSGraphics::SetDirtyStates");
		stl::detour_thunk<BSGraphics_SetDirtyStates>(REL::RelocationID(75580, 77386));

		logger::info("Hooking BSGraphics::Renderer::InitD3D");
		stl::write_thunk_call<BSGraphics_Renderer_Init_InitD3D>(REL::RelocationID(75595, 77226).address() + REL::Relocate(0x50, 0x2BC));

		logger::info("Hooking WndProcHandler");
		stl::write_thunk_call<RegisterClassA_Hook, 6>(REL::VariantID(75591, 77226, 0xDC4B90).address() + REL::VariantOffset(0x8E, 0x15C, 0x99).offset());

		logger::info("Hooking BSShaderRenderTargets::Create");
		stl::detour_thunk<BSShaderRenderTargets_Create>(REL::RelocationID(100458, 107175));

		logger::info("Hooking BSShaderRenderTargets::Create::CreateRenderTarget(s)");
		stl::write_thunk_call<CreateRenderTarget_Main>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x3F0, 0x3F3, 0x548));
		stl::write_thunk_call<CreateRenderTarget_Normals>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x458, 0x45B, 0x5B0));
		stl::write_thunk_call<CreateRenderTarget_NormalsSwap>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x46B, 0x46E, 0x5C3));
		stl::write_thunk_call<CreateRenderTarget_MotionVectors>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x4F0, 0x4EF, 0x64E));

		stl::write_thunk_call<CreateRenderTarget_RefractionNormals>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x503, 0x502, 0x661));
		stl::write_thunk_call<CreateRenderTarget_UnderwaterMask>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0xB19, 0xB19, 0xE06));

		stl::write_thunk_call<CreateDepthStencil_PrecipitationMask>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0x1245, 0x123B, 0x1917));
		stl::write_thunk_call<CreateCubemapRenderTarget_Reflections>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0xA25, 0xA25, 0xCD2));
		stl::write_thunk_call<CreateDepthStencil_Reflections>(REL::RelocationID(100458, 107175).address() + REL::Relocate(0xA59, 0xA59, 0xD13));

		stl::write_thunk_call<Main_Update>(REL::RelocationID(35551, 36544).address() + REL::Relocate(0x11F, 0x160));
		// (44f) Probes on the calls inside Main::Update (engine CPU split, Reflex render-start markers).
		Util::EngineTiming::InstallUpdateProbes();

		logger::info("Hooking BSImagespaceShader");
		stl::detour_thunk<CSShadersSupport::BSImagespaceShader_DispatchComputeShader>(REL::RelocationID(100952, 107734));

		logger::info("Hooking BSComputeShader");
		stl::write_vfunc<0x02, CSShadersSupport::BSComputeShader_Dispatch>(RE::VTABLE_BSComputeShader[0]);

		logger::info("Hooking Renderer::DispatchCSShader");
		stl::detour_thunk<CSShadersSupport::Renderer_DispatchCSShader>(REL::RelocationID(75532, 77329));

		// (batch 39) Render-pass entry and depth-prepass bracket. Installed here, before the
		// features' PostPostLoad, so call-site hooks on RenderBatches (Terrain Blending, Interior
		// Sun) still read the original call target and then chain into this detour.
		Batch39Engine::InstallHooks();

		logger::info("Hooking TESWaterReflections::Update_Actor::GetLOSPosition for Sky Reflection Fix");
		stl::write_thunk_call<TESWaterReflections_Update_Actor_GetLOSPosition>(REL::RelocationID(31373, 32160).address() + REL::Relocate(0x1AD, 0x1CA, 0x1ed));

		logger::info("Installing SetupGeometry hooks");
		stl::write_vfunc<0x6, EffectExtensions::BSEffectShader_SetupGeometry>(RE::VTABLE_BSEffectShader[0]);
		stl::write_vfunc<0x7, EffectExtensions::BSEffectShader_RestoreGeometry>(RE::VTABLE_BSEffectShader[0]);
		stl::write_vfunc<0x6, EffectExtensions::BSParticleShader_SetupGeometry>(RE::VTABLE_BSParticleShader[0]);
		stl::write_vfunc<0x7, EffectExtensions::BSParticleShader_RestoreGeometry>(RE::VTABLE_BSParticleShader[0]);
		stl::write_vfunc<0x6, EffectExtensions::BSSkyShader_SetupGeometry>(RE::VTABLE_BSSkyShader[0]);  // (53i) sky draw census
		stl::write_vfunc<0x6, LightingExtensions::BSLightingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
		stl::write_thunk_call<GrassExtensions::BSGrassShaderProperty_ctor>(REL::RelocationID(15214, 15383).address() + REL::Relocate(0x45B, 0x4F5));
		stl::write_vfunc<0x6, GrassExtensions::BSGrassShader_SetupGeometry>(RE::VTABLE_BSGrassShader[0]);

		logger::info("Hooking TESObjectLAND");
		stl::detour_thunk<TESObjectLAND_SetupMaterial>(REL::RelocationID(18368, 18791));

		logger::info("Hooking BSLightingShader");
		stl::write_vfunc<0x4, BSLightingShader_SetupMaterial>(RE::VTABLE_BSLightingShader[0]);

		// Patch render space in BSLightingShader::SetupGeometry to always use world space
		// The variable updateEyePosition is set to 1 when not skinned. By patching to be 0 it will always use world space
		// We offset from the base address of the containing function to the start of the patch
		{
			logger::info("Patching BSLightingShader::SetupGeometry::updateEyePosition");
			auto setupGeometryUpdateRenderSpace = REL::RelocationID(100565, 107300).address();

			if (REL::Module::IsAE()) {
				std::uint8_t patch[] = { 0x41, 0x83, 0xE7, 0x00 };  // and r15d, 0
				REL::safe_write(setupGeometryUpdateRenderSpace + 0x71, patch, sizeof(patch));
			} else if (REL::Module::IsVR()) {
				std::uint8_t patch[] = { 0x41, 0x83, 0xE4, 0x00 };  // and r12d, 0
				REL::safe_write(setupGeometryUpdateRenderSpace + 0x65, patch, sizeof(patch));
			} else {
				std::uint8_t patch1[] = { 0xB8, 0x00, 0x00 };  // mov eax, 0
				REL::safe_write(setupGeometryUpdateRenderSpace + 0x73, patch1, sizeof(patch1));

				std::uint8_t patch2[] = { 0x45, 0x31, 0xC9 };  // xor r9d, r9d (zeros r9d)
				REL::safe_write(setupGeometryUpdateRenderSpace + 0x36D, patch2, sizeof(patch2));

				std::uint8_t patch3[] = { 0x45, 0x31, 0xC0 };  // xor r8d, r8d (zeros r8d)
				REL::safe_write(setupGeometryUpdateRenderSpace + 0x378, patch3, sizeof(patch3));
			}
		}

		stl::write_thunk_call<BSLightingShader_SetupGeometry_GeometrySetupConstantPointLights>(REL::RelocationID(100565, 107300).address() + REL::Relocate(0x523, 0xB0E, 0x5FE));
	}

	void InstallEarlyHooks()
	{
		if (!globals::features::upscaling.loaded) {
			logger::info("Hooking D3D11CreateDeviceAndSwapChain");
			*(uintptr_t*)&ptrD3D11CreateDeviceAndSwapChain = SKSE::PatchIAT(hk_D3D11CreateDeviceAndSwapChain, "d3d11.dll", "D3D11CreateDeviceAndSwapChain");
		}

		logger::info("Hooking CreateDXGIFactory");
		*(uintptr_t*)&ptrCreateDXGIFactory = SKSE::PatchIAT(hk_CreateDXGIFactory, "dxgi.dll", !REL::Module::IsVR() ? "CreateDXGIFactory" : "CreateDXGIFactory1");
	}
}
