#include "ShaderCache.h"

#include <d3dcompiler.h>
#include <fstream>
#include <limits>
#include <map>
#include <set>

#include "Deferred.h"
#include "Menu.h"  // (54o) the skip key (WaitForCompilation)
#include "State.h"
#include "Utils/CompileDedupe.h"
#include "Utils/CompileShaderRetention.h"
#include "Utils/D3D.h"  // (54o) the session's shader objects
#include "Utils/FrameTrace.h"
#include "Utils/RuntimeCompile.h"  // (54o)
#include "Utils/ShaderCompileFlags.h"
#include "Utils/WorldTiming.h"
#include "Utils/ShaderContentStore.h"

#include "Features/DynamicCubemaps.h"
#include "Features/GrassOptimizations.h"
#include "Features/LightLimitFix.h"  // (S4) VISIBILITY_CONTRACT needs Light Limit Fix
#include "Features/RayTracing.h"     // (S4) VISIBILITY_CONTRACT: "Visibility Rules" as latched at launch

namespace SIE
{
	/**
	 * @brief (44j) Include handler for D3DPreprocess covering the same directories as
	 * D3D_COMPILE_STANDARD_FILE_INCLUDE: the initial source file's directory (Data/Shaders),
	 * the including file's directory, then the working directory.
	 * D3DPreprocess is not documented to accept the standard handler, so it gets this one.
	 * Whatever it resolves is what gets hashed and compiled, so key and bytecode always match.
	 */
	class ShaderIncludeHandler : public ID3DInclude
	{
	public:
		explicit ShaderIncludeHandler(std::filesystem::path a_baseDir) :
			baseDir(std::move(a_baseDir)) {}

		HRESULT Open(D3D_INCLUDE_TYPE, LPCSTR pFileName, LPCVOID pParentData, LPCVOID* ppData, UINT* pBytes) override
		{
			try {
				*ppData = nullptr;
				*pBytes = 0;
				const std::filesystem::path name(pFileName);
				std::vector<std::filesystem::path> candidates;
				if (name.is_absolute()) {
					candidates.push_back(name);
				} else {
					// Data/Shaders first: every include in this tree is written relative to it, so the common
					// case costs one open instead of a failed probe in the parent's directory (slow under MO2).
					candidates.push_back(baseDir / name);
					if (const auto parent = parentDirs.find(pParentData); parent != parentDirs.end())
						candidates.push_back(parent->second / name);
					candidates.push_back(name);
				}
				for (const auto& candidate : candidates) {
					std::ifstream ifs(candidate, std::ios::binary | std::ios::ate);
					if (!ifs)
						continue;
					const std::streamsize size = ifs.tellg();
					if (size < 0)
						continue;
					ifs.seekg(0, std::ios::beg);
					auto buffer = std::make_unique<std::vector<char>>(static_cast<size_t>(size) + 1, '\0');
					if (size > 0 && !ifs.read(buffer->data(), size))
						continue;
					const char* data = buffer->data();
					parentDirs[data] = candidate.parent_path();
					buffers.push_back(std::move(buffer));
					*ppData = data;
					*pBytes = static_cast<UINT>(size);
					return S_OK;
				}
			} catch (...) {
			}
			return E_FAIL;
		}

		HRESULT Close(LPCVOID) override
		{
			// Buffers stay owned until the handler goes away; the preprocessor may still map a parent pointer.
			return S_OK;
		}

	private:
		std::filesystem::path baseDir;
		std::vector<std::unique_ptr<std::vector<char>>> buffers;
		std::unordered_map<LPCVOID, std::filesystem::path> parentDirs;
	};

	namespace SShaderCache
	{
		static void GetShaderDefines(const RE::BSShader&, uint32_t, D3D_SHADER_MACRO*);
		static std::string GetShaderString(ShaderClass, const RE::BSShader&, uint32_t, bool = false);
		/**
		 * @brief Resolve image-space shader descriptor when applicable.
		 *
		 * If @p shader is an image-space shader, attempts to map it to a
		 * runtime image-space descriptor via GetImagespaceShaderDescriptor and
		 * returns true on success. If the shader is not image-space the
		 * function returns true and leaves @p descriptor unchanged. Returns
		 * false only when the shader is image-space and no valid descriptor
		 * could be resolved.
		 *
		 * This helper is used by the shader loading and caching code paths to
		 * determine whether an image-space shader can be loaded or cached. If
		 * this function returns false the caller should skip loading/compiling
		 * and caching that shader.
		 *
		 * @param shader The shader to resolve (may be an image-space shader).
		 * @param[out] descriptor Resolved descriptor for image-space shaders.
		 * @return True if descriptor is valid or not applicable, false on failure.
		 */
		static bool ResolveImageSpaceDescriptor(const RE::BSShader& shader, uint32_t& descriptor);
		/**
		@brief Get the BSShader::Type from the ShaderString
		@param a_key The key generated from GetShaderString
		@return A string with a valid BSShader::Type
		*/
		static std::string GetTypeFromShaderString(const std::string&);
		/** @brief (54o) The one map from a shader's source file name (BSShader::fxpFilename, a key's first field, a watched file's stem) to
		its BSShader::Type: the names that differ from the enum's (RunGrass -> Grass; IS* and ReflectionsRayTracing -> ImageSpace), else the
		enum name itself (case-insensitive). */
		static std::optional<RE::BSShader::Type> TypeOfShaderFile(std::string_view a_file);
		constexpr const char* VertexShaderProfile = "vs_5_0";
		constexpr const char* PixelShaderProfile = "ps_5_0";
		constexpr const char* ComputeShaderProfile = "cs_5_0";

		static std::wstring GetShaderPath(const std::string_view& name)
		{
			return std::format(L"Data/Shaders/{}.hlsl", std::wstring(name.begin(), name.end()));
		}

		static const char* GetShaderProfile(ShaderClass shaderClass)
		{
			switch (shaderClass) {
			case ShaderClass::Vertex:
				return VertexShaderProfile;
			case ShaderClass::Pixel:
				return PixelShaderProfile;
			case ShaderClass::Compute:
				return ComputeShaderProfile;
			}
			return nullptr;
		}

		uint32_t GetTechnique(uint32_t descriptor)
		{
			return 0x3F & (descriptor >> 24);
		}

		static void GetLightingShaderDefines(uint32_t descriptor, std::span<D3D_SHADER_MACRO> defines)
		{
			static REL::Relocation<void(uint32_t, D3D_SHADER_MACRO*)> VanillaGetLightingShaderDefines(RELOCATION_ID(101631, 108698));
			VanillaGetLightingShaderDefines(descriptor, defines.data());

			size_t lastIndex = std::ranges::find_if(defines, [](const D3D_SHADER_MACRO& macro) { return macro.Name == nullptr; }) - defines.begin();

			if (descriptor & static_cast<uint32_t>(ShaderCache::LightingShaderFlags::Deferred)) {
				defines[lastIndex++] = { "DEFERRED", nullptr };
			}
			if ((descriptor & static_cast<uint32_t>(ShaderCache::LightingShaderFlags::TruePbr)) != 0) {
				defines[lastIndex++] = { "TRUE_PBR", nullptr };
				if ((descriptor & static_cast<uint32_t>(ShaderCache::LightingShaderFlags::AnisoLighting)) != 0) {
					defines[lastIndex++] = { "GLINT", nullptr };
				}
			}
			// (49d) Landscape Seams. Bit 5 was never set in a lighting descriptor before 49d (TruePBR's GetRenderPasses clears
			// bits 3-5), so no existing descriptor gains this define and no cache key changes: no SHADER_CACHE_VERSION bump.
			if ((descriptor & static_cast<uint32_t>(ShaderCache::LightingShaderFlags::LandscapeSeams)) != 0) {
				const auto technique = static_cast<ShaderCache::LightingShaderTechniques>(GetTechnique(descriptor));
				if (technique == ShaderCache::LightingShaderTechniques::MTLand || technique == ShaderCache::LightingShaderTechniques::MTLandLODBlend)
					defines[lastIndex++] = { "LANDSCAPE_SEAMS", nullptr };
			}

			for (auto* feature : Feature::GetFeatureList()) {
				if (feature->loaded && feature->HasShaderDefine(RE::BSShader::Type::Lighting)) {
					defines[lastIndex++] = { feature->GetShaderDefineName().data(), nullptr };
				}
			}
			// (S4, tools\screfrender\s4-definitions.md amendment 9) "Visibility Rules: New" at launch: the visibility contract's Lighting permutation
			// (RayTracing/VisibilityContract.hlsli). Old: the define is absent, so no Old key changes. Needs Ray Tracing's and Light Limit Fix's
			// defines (the contract include sits inside their block). Latched once per session: switching never recompiles in play.
			if (globals::features::rayTracing.ContractInBuild())
				defines[lastIndex++] = { "VISIBILITY_CONTRACT", nullptr };

			defines[lastIndex] = { nullptr, nullptr };
		}

		static void GetBloodSplaterShaderDefines(uint32_t descriptor, std::span<D3D_SHADER_MACRO> defines)
		{
			size_t lastIndex = 0;
			if (descriptor == static_cast<uint32_t>(ShaderCache::BloodSplatterShaderTechniques::Splatter)) {
				defines[lastIndex++] = { "SPLATTER", nullptr };
			} else if (descriptor == static_cast<uint32_t>(ShaderCache::BloodSplatterShaderTechniques::Flare)) {
				defines[lastIndex++] = { "FLARE", nullptr };
			}

			for (auto* feature : Feature::GetFeatureList()) {
				if (feature->loaded && feature->HasShaderDefine(RE::BSShader::Type::BloodSplatter)) {
					defines[lastIndex++] = { feature->GetShaderDefineName().data(), nullptr };
				}
			}

			defines[lastIndex] = { nullptr, nullptr };
		}

		static void GetDistantTreeShaderDefines(uint32_t descriptor, std::span<D3D_SHADER_MACRO> defines)
		{
			const auto technique = descriptor & 1;
			size_t lastIndex = 0;
			if (technique == static_cast<uint32_t>(ShaderCache::DistantTreeShaderTechniques::Depth)) {
				defines[lastIndex++] = { "RENDER_DEPTH", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::DistantTreeShaderFlags::AlphaTest)) {
				defines[lastIndex++] = { "DO_ALPHA_TEST", nullptr };
			}

			if (descriptor & static_cast<uint32_t>(ShaderCache::DistantTreeShaderFlags::Deferred)) {
				defines[lastIndex++] = { "DEFERRED", nullptr };
			}

			for (auto* feature : Feature::GetFeatureList()) {
				if (feature->loaded && feature->HasShaderDefine(RE::BSShader::Type::DistantTree)) {
					defines[lastIndex++] = { feature->GetShaderDefineName().data(), nullptr };
				}
			}

			defines[lastIndex] = { nullptr, nullptr };
		}

		static void GetSkyShaderDefines(uint32_t descriptor, std::span<D3D_SHADER_MACRO> defines)
		{
			using enum ShaderCache::SkyShaderTechniques;

			const auto technique = static_cast<ShaderCache::SkyShaderTechniques>(descriptor & 255);
			size_t lastIndex = 0;
			switch (technique) {
			case SunOcclude:
				{
					defines[lastIndex++] = { "OCCLUSION", nullptr };
					break;
				}
			case SunGlare:
				{
					defines[lastIndex++] = { "TEX", nullptr };
					defines[lastIndex++] = { "DITHER", nullptr };
					break;
				}
			case MoonAndStarsMask:
				{
					defines[lastIndex++] = { "TEX", nullptr };
					defines[lastIndex++] = { "MOONMASK", nullptr };
					break;
				}
			case Stars:
				{
					defines[lastIndex++] = { "HORIZFADE", nullptr };
					break;
				}
			case Clouds:
				{
					defines[lastIndex++] = { "TEX", nullptr };
					defines[lastIndex++] = { "CLOUDS", nullptr };
					break;
				}
			case CloudsLerp:
				{
					defines[lastIndex++] = { "TEX", nullptr };
					defines[lastIndex++] = { "CLOUDS", nullptr };
					defines[lastIndex++] = { "TEXLERP", nullptr };
					break;
				}
			case CloudsFade:
				{
					defines[lastIndex++] = { "TEX", nullptr };
					defines[lastIndex++] = { "CLOUDS", nullptr };
					defines[lastIndex++] = { "TEXFADE", nullptr };
					break;
				}
			case Texture:
				{
					defines[lastIndex++] = { "TEX", nullptr };
					break;
				}
			case Sky:
				{
					defines[lastIndex++] = { "DITHER", nullptr };
					break;
				}
			}

			// (48n) The capture bit is not the deferred pass; no descriptor the game sends has it, so every existing key keeps its defines.
			constexpr auto captureFlag = static_cast<uint32_t>(ShaderCache::SkyShaderFlags::CloudShadowsCapture);
			uint32_t flags = (descriptor & ~captureFlag) >> 8;

			if (flags) {
				defines[lastIndex++] = { "DEFERRED", nullptr };
			}
			if (descriptor & captureFlag) {
				defines[lastIndex++] = { "CLOUD_SHADOWS_CAPTURE", nullptr };
			}

			for (auto* feature : Feature::GetFeatureList()) {
				if (feature->loaded && feature->HasShaderDefine(RE::BSShader::Type::Sky)) {
					defines[lastIndex++] = { feature->GetShaderDefineName().data(), nullptr };
				}
			}

			defines[lastIndex] = { nullptr, nullptr };
		}

		static void GetGrassShaderDefines(uint32_t descriptor, std::span<D3D_SHADER_MACRO> defines)
		{
			const auto technique = descriptor & 0b1111;
			size_t lastIndex = 0;
			if (technique == static_cast<uint32_t>(ShaderCache::GrassShaderTechniques::RenderDepth)) {
				defines[lastIndex++] = { "RENDER_DEPTH", nullptr };
			} else if (technique == static_cast<uint32_t>(ShaderCache::GrassShaderTechniques::TruePbr)) {
				defines[lastIndex++] = { "TRUE_PBR", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::GrassShaderFlags::AlphaTest)) {
				defines[lastIndex++] = { "DO_ALPHA_TEST", nullptr };
			}

			for (auto* feature : Feature::GetFeatureList()) {
				if (feature->loaded && feature->HasShaderDefine(RE::BSShader::Type::Grass)) {
					defines[lastIndex++] = { feature->GetShaderDefineName().data(), nullptr };
				}
			}

			// Selected per draw by Grass Optimizations; the engine never sets this bit, so the
			// regular permutations compile exactly as without the feature.
			if ((descriptor & static_cast<uint32_t>(ShaderCache::GrassShaderFlags::Optimized)) && globals::features::grassOptimizations.loaded) {
				defines[lastIndex++] = { globals::features::grassOptimizations.GetShaderDefineName().data(), nullptr };
			}

			defines[lastIndex] = { nullptr, nullptr };
		}

		static void GetParticleShaderDefines(uint32_t descriptor, std::span<D3D_SHADER_MACRO> defines)
		{
			using enum ShaderCache::ParticleShaderTechniques;

			const auto technique = static_cast<ShaderCache::ParticleShaderTechniques>(descriptor);
			size_t lastIndex = 0;
			switch (technique) {
			case ParticlesGryColor:
				{
					defines[lastIndex++] = { "GRAYSCALE_TO_COLOR", nullptr };
					break;
				}
			case ParticlesGryAlpha:
				{
					defines[lastIndex++] = { "GRAYSCALE_TO_ALPHA", nullptr };
					break;
				}
			case ParticlesGryColorAlpha:
				{
					defines[lastIndex++] = { "GRAYSCALE_TO_COLOR", nullptr };
					defines[lastIndex++] = { "GRAYSCALE_TO_ALPHA", nullptr };
					break;
				}
			case EnvCubeSnow:
				{
					defines[lastIndex++] = { "ENVCUBE", nullptr };
					defines[lastIndex++] = { "SNOW", nullptr };
					break;
				}
			case EnvCubeRain:
				{
					defines[lastIndex++] = { "ENVCUBE", nullptr };
					defines[lastIndex++] = { "RAIN", nullptr };
					break;
				}
			}

			for (auto* feature : Feature::GetFeatureList()) {
				if (feature->loaded && feature->HasShaderDefine(RE::BSShader::Type::Particle)) {
					defines[lastIndex++] = { feature->GetShaderDefineName().data(), nullptr };
				}
			}

			defines[lastIndex] = { nullptr, nullptr };
		}

		static void GetEffectShaderDefines(uint32_t descriptor, std::span<D3D_SHADER_MACRO> defines)
		{
			size_t lastIndex = 0;

			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::Vc)) {
				defines[lastIndex++] = { "VC", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::TexCoord)) {
				defines[lastIndex++] = { "TEXCOORD", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::TexCoordIndex)) {
				defines[lastIndex++] = { "TEXCOORD_INDEX", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::Skinned)) {
				defines[lastIndex++] = { "SKINNED", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::Normals)) {
				defines[lastIndex++] = { "NORMALS", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::BinormalTangent)) {
				defines[lastIndex++] = { "BINORMAL_TANGENT", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::Texture)) {
				defines[lastIndex++] = { "TEXTURE", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::IndexedTexture)) {
				defines[lastIndex++] = { "INDEXED_TEXTURE", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::Falloff)) {
				defines[lastIndex++] = { "FALLOFF", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::AddBlend)) {
				defines[lastIndex++] = { "ADDBLEND", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::MultBlend)) {
				defines[lastIndex++] = { "MULTBLEND", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::Particles)) {
				defines[lastIndex++] = { "PARTICLES", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::StripParticles)) {
				defines[lastIndex++] = { "STRIP_PARTICLES", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::Blood)) {
				defines[lastIndex++] = { "BLOOD", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::Membrane)) {
				defines[lastIndex++] = { "MEMBRANE", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::Lighting)) {
				defines[lastIndex++] = { "LIGHTING", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::ProjectedUv)) {
				defines[lastIndex++] = { "PROJECTED_UV", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::Soft)) {
				defines[lastIndex++] = { "SOFT", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::GrayscaleToColor)) {
				defines[lastIndex++] = { "GRAYSCALE_TO_COLOR", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::GrayscaleToAlpha)) {
				defines[lastIndex++] = { "GRAYSCALE_TO_ALPHA", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::IgnoreTexAlpha)) {
				defines[lastIndex++] = { "IGNORE_TEX_ALPHA", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::MultBlendDecal)) {
				defines[lastIndex++] = { "MULTBLEND_DECAL", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::AlphaTest)) {
				defines[lastIndex++] = { "ALPHA_TEST", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::SkyObject)) {
				defines[lastIndex++] = { "SKY_OBJECT", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::MsnSpuSkinned)) {
				defines[lastIndex++] = { "MSN_SPU_SKINNED", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::MotionVectorsNormals)) {
				defines[lastIndex++] = { "MOTIONVECTORS_NORMALS", nullptr };
			}

			if (descriptor & static_cast<uint32_t>(ShaderCache::EffectShaderFlags::Deferred)) {
				defines[lastIndex++] = { "DEFERRED", nullptr };
			}

			for (auto* feature : Feature::GetFeatureList()) {
				if (feature->loaded && feature->HasShaderDefine(RE::BSShader::Type::Effect)) {
					defines[lastIndex++] = { feature->GetShaderDefineName().data(), nullptr };
				}
			}

			defines[lastIndex] = { nullptr, nullptr };
		}

		static void GetWaterShaderDefines(uint32_t descriptor, std::span<D3D_SHADER_MACRO> defines)
		{
			size_t lastIndex = 0;
			defines[lastIndex++] = { "WATER", nullptr };
			defines[lastIndex++] = { "FOG", nullptr };

			if (descriptor & static_cast<uint32_t>(ShaderCache::WaterShaderFlags::Vc)) {
				defines[lastIndex++] = { "VC", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::WaterShaderFlags::NormalTexCoord)) {
				defines[lastIndex++] = { "NORMAL_TEXCOORD", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::WaterShaderFlags::Reflections)) {
				defines[lastIndex++] = { "REFLECTIONS", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::WaterShaderFlags::Refractions)) {
				defines[lastIndex++] = { "REFRACTIONS", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::WaterShaderFlags::Depth)) {
				defines[lastIndex++] = { "DEPTH", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::WaterShaderFlags::Interior)) {
				defines[lastIndex++] = { "INTERIOR", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::WaterShaderFlags::Wading)) {
				defines[lastIndex++] = { "WADING", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::WaterShaderFlags::VertexAlphaDepth)) {
				defines[lastIndex++] = { "VERTEX_ALPHA_DEPTH", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::WaterShaderFlags::Cubemap)) {
				defines[lastIndex++] = { "CUBEMAP", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::WaterShaderFlags::Flowmap)) {
				defines[lastIndex++] = { "FLOWMAP", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(ShaderCache::WaterShaderFlags::BlendNormals)) {
				defines[lastIndex++] = { "BLEND_NORMALS", nullptr };
			}

			const auto technique = (descriptor >> 11) & 0xF;
			if (technique == static_cast<uint32_t>(ShaderCache::WaterShaderTechniques::Underwater)) {
				defines[lastIndex++] = { "UNDERWATER", nullptr };
			} else if (technique == static_cast<uint32_t>(ShaderCache::WaterShaderTechniques::Lod)) {
				defines[lastIndex++] = { "LOD", nullptr };
			} else if (technique == static_cast<uint32_t>(ShaderCache::WaterShaderTechniques::Stencil)) {
				defines[lastIndex++] = { "STENCIL", nullptr };
			} else if (technique == static_cast<uint32_t>(ShaderCache::WaterShaderTechniques::Simple)) {
				defines[lastIndex++] = { "SIMPLE", nullptr };
			} else if (technique < 8) {
				static constexpr std::array<const char*, 8> numLightDefines = { { "0", "1", "2", "3", "4",
					"5", "6", "7" } };
				defines[lastIndex++] = { "SPECULAR", nullptr };
				defines[lastIndex++] = { "NUM_SPECULAR_LIGHTS", numLightDefines[technique] };
			}

			for (auto* feature : Feature::GetFeatureList()) {
				if (feature->loaded && feature->HasShaderDefine(RE::BSShader::Type::Water)) {
					defines[lastIndex++] = { feature->GetShaderDefineName().data(), nullptr };
				}
			}

			defines[lastIndex] = { nullptr, nullptr };
		}

		static void GetUtilityShaderDefines(uint32_t descriptor, std::span<D3D_SHADER_MACRO> defines)
		{
			using enum ShaderCache::UtilityShaderFlags;

			size_t lastIndex = 0;

			if (descriptor & static_cast<uint32_t>(Vc)) {
				defines[lastIndex++] = { "VC", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(Texture)) {
				defines[lastIndex++] = { "TEXTURE", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(Skinned)) {
				defines[lastIndex++] = { "SKINNED", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(Normals)) {
				defines[lastIndex++] = { "NORMALS", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(AlphaTest)) {
				defines[lastIndex++] = { "ALPHA_TEST", nullptr };
			}

			if (descriptor & static_cast<uint32_t>(LodLandscape)) {
				if (descriptor &
					(static_cast<uint32_t>(RenderShadowmask) |
						static_cast<uint32_t>(RenderShadowmaskSpot))) {
					defines[lastIndex++] = { "FOCUS_SHADOW", nullptr };
				} else {
					defines[lastIndex++] = { "LOD_LANDSCAPE", nullptr };
				}
			}

			if ((descriptor & static_cast<uint32_t>(RenderNormal)) &&
				!(descriptor & static_cast<uint32_t>(RenderNormalClear))) {
				defines[lastIndex++] = { "RENDER_NORMAL", nullptr };

			} else if (!(descriptor & static_cast<uint32_t>(RenderNormal)) &&
					   (descriptor & static_cast<uint32_t>(RenderNormalClear))) {
				defines[lastIndex++] = { "RENDER_NORMAL_CLEAR", nullptr };

			} else if ((descriptor & static_cast<uint32_t>(RenderNormal)) &&
					   (descriptor & static_cast<uint32_t>(RenderNormalClear))) {
				defines[lastIndex++] = { "STENCIL_ABOVE_WATER", nullptr };
			}

			if (descriptor & static_cast<uint32_t>(RenderNormalFalloff)) {
				defines[lastIndex++] = { "RENDER_NORMAL_FALLOFF", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(RenderNormalClamp)) {
				defines[lastIndex++] = { "RENDER_NORMAL_CLAMP", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(RenderDepth)) {
				defines[lastIndex++] = { "RENDER_DEPTH", nullptr };
			}

			if (descriptor & static_cast<uint32_t>(OpaqueEffect)) {
				defines[lastIndex++] = { "OPAQUE_EFFECT", nullptr };

				if (!(descriptor & static_cast<uint32_t>(RenderShadowmap)) &&
					(descriptor & static_cast<uint32_t>(AdditionalAlphaMask))) {
					defines[lastIndex++] = { "ADDITIONAL_ALPHA_MASK", nullptr };
				}
				if (descriptor & static_cast<uint32_t>(GrayscaleToAlpha)) {
					defines[lastIndex++] = { "GRAYSCALE_TO_ALPHA", nullptr };
				}
			} else {
				if (descriptor & static_cast<uint32_t>(RenderShadowmap)) {
					defines[lastIndex++] = { "RENDER_SHADOWMAP", nullptr };

					if (descriptor & static_cast<uint32_t>(RenderShadowmapPb)) {
						defines[lastIndex++] = { "RENDER_SHADOWMAP_PB", nullptr };
					}
				} else if (descriptor &
						   static_cast<uint32_t>(AdditionalAlphaMask)) {
					defines[lastIndex++] = { "ADDITIONAL_ALPHA_MASK", nullptr };
				}
				if (descriptor & static_cast<uint32_t>(RenderShadowmapClamped)) {
					defines[lastIndex++] = { "RENDER_SHADOWMAP_CLAMPED", nullptr };
				}
			}

			if (descriptor & static_cast<uint32_t>(GrayscaleMask)) {
				defines[lastIndex++] = { "GRAYSCALE_MASK", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(RenderShadowmask)) {
				defines[lastIndex++] = { "RENDER_SHADOWMASK", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(RenderShadowmaskSpot)) {
				defines[lastIndex++] = { "RENDER_SHADOWMASKSPOT", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(RenderShadowmaskPb)) {
				defines[lastIndex++] = { "RENDER_SHADOWMASKPB", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(RenderShadowmaskDpb)) {
				defines[lastIndex++] = { "RENDER_SHADOWMASKDPB", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(RenderBaseTexture)) {
				defines[lastIndex++] = { "RENDER_BASE_TEXTURE", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(TreeAnim)) {
				defines[lastIndex++] = { "TREE_ANIM", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(LodObject)) {
				defines[lastIndex++] = { "LOD_OBJECT", nullptr };
			}
			if (descriptor & static_cast<uint32_t>(LocalMapFogOfWar)) {
				defines[lastIndex++] = { "LOCALMAP_FOGOFWAR", nullptr };
			}

			if (descriptor & (static_cast<uint32_t>(RenderShadowmask) |
								 static_cast<uint32_t>(RenderShadowmaskDpb) |
								 static_cast<uint32_t>(RenderShadowmaskPb) |
								 static_cast<uint32_t>(RenderShadowmaskSpot))) {
				static constexpr std::array<const char*, 5> shadowFilters = { { "0", "1", "2",
					"3", "4" } };
				const size_t shadowFilterIndex = std::clamp((descriptor >> 17) & 0b111, 0u, 4u);
				defines[lastIndex++] = { "SHADOWFILTER", shadowFilters[shadowFilterIndex] };
			} else if ((!(descriptor & static_cast<uint32_t>(OpaqueEffect)) &&
						   (descriptor &
							   static_cast<uint32_t>(RenderShadowmap))) ||
					   (descriptor & static_cast<uint32_t>(RenderDepth))) {
				if (descriptor & static_cast<uint32_t>(DepthWriteDecals)) {
					defines[lastIndex++] = { "DEPTH_WRITE_DECALS", nullptr };
				}
			} else {
				if (descriptor & (static_cast<uint32_t>(DepthWriteDecals) |
									 static_cast<uint32_t>(DebugColor))) {
					defines[lastIndex++] = { "DEBUG_COLOR", nullptr };
				}
				if (descriptor & static_cast<uint32_t>(DebugShadowSplit)) {
					defines[lastIndex++] = { "DEBUG_SHADOWSPLIT", nullptr };
				}
			}

			defines[lastIndex++] = { "SHADOWSPLITCOUNT", "3" };

			if ((descriptor & 0x14000) != 0x14000 &&
				((descriptor & 0x20004000) == 0x4000 || (descriptor & 0x1E02000) == 0x2000) &&
				!(descriptor & 0x80) && (descriptor & 0x14000) != 0x10000) {
				defines[lastIndex++] = { "NO_PIXEL_SHADER", nullptr };
			}

			defines[lastIndex++] = { nullptr, nullptr };
		}

		static void GetImagespaceShaderDefines(const RE::BSShader& shader, std::span<D3D_SHADER_MACRO> defines)
		{
			auto& isShader = const_cast<RE::BSImagespaceShader&>(static_cast<const RE::BSImagespaceShader&>(shader));
			auto* macros = reinterpret_cast<RE::BSImagespaceShader::ShaderMacro*>(defines.data());
			isShader.GetShaderMacros(macros);
			size_t lastIndex = std::ranges::find_if(defines, [](const D3D_SHADER_MACRO& macro) { return macro.Name == nullptr; }) - defines.begin();
			for (auto* feature : Feature::GetFeatureList()) {
				if (feature->loaded && feature->HasShaderDefine(RE::BSShader::Type::ImageSpace)) {
					defines[lastIndex++] = { feature->GetShaderDefineName().data(), nullptr };
					auto options = feature->GetShaderDefineOptions();
					if (!options.empty()) {
						for (auto& option : options) {
							const char* definition = option.second.empty() ? nullptr : option.second.data();
							defines[lastIndex++] = { option.first.data(), definition };
						}
					}
				}
			}
			defines[lastIndex] = { nullptr, nullptr };
			return;
		}

		static void GetShaderDefines(const RE::BSShader& shader, uint32_t descriptor, std::span<D3D_SHADER_MACRO> defines)
		{
			switch (shader.shaderType.get()) {
			case RE::BSShader::Type::Grass:
				GetGrassShaderDefines(descriptor, defines);
				break;
			case RE::BSShader::Type::Sky:
				GetSkyShaderDefines(descriptor, defines);
				break;
			case RE::BSShader::Type::Water:
				GetWaterShaderDefines(descriptor, defines);
				break;
			case RE::BSShader::Type::BloodSplatter:
				GetBloodSplaterShaderDefines(descriptor, defines);
				break;
			case RE::BSShader::Type::ImageSpace:
				GetImagespaceShaderDefines(shader, defines);
				break;
			case RE::BSShader::Type::Lighting:
				GetLightingShaderDefines(descriptor, defines);
				break;
			case RE::BSShader::Type::DistantTree:
				GetDistantTreeShaderDefines(descriptor, defines);
				break;
			case RE::BSShader::Type::Particle:
				GetParticleShaderDefines(descriptor, defines);
				break;
			case RE::BSShader::Type::Effect:
				GetEffectShaderDefines(descriptor, defines);
				break;
			case RE::BSShader::Type::Utility:
				GetUtilityShaderDefines(descriptor, defines);
				break;
			}
		}

		static std::array<std::array<std::unordered_map<std::string, int32_t>,
							  static_cast<size_t>(ShaderClass::Total)>,
			static_cast<size_t>(RE::BSShader::Type::Total)>
		GetVariableIndices()
		{
			std::array<std::array<std::unordered_map<std::string, int32_t>,
						   static_cast<size_t>(ShaderClass::Total)>,
				static_cast<size_t>(RE::BSShader::Type::Total)>
				result;

			auto& lightingVS =
				result[static_cast<size_t>(RE::BSShader::Type::Lighting)][static_cast<size_t>(ShaderClass::Vertex)];
			lightingVS = {
				{ "World", 0 },
				{ "PreviousWorld", 1 },
				{ "EyePosition", 2 },
				{ "LandBlendParams", 3 },
				{ "TreeParams", 4 },
				{ "WindTimers", 5 },
				{ "TextureProj", 6 },
				{ "IndexScale", 7 },
				{ "WorldMapOverlayParameters", 8 },
				{ "LeftEyeCenter", 9 },
				{ "RightEyeCenter", 10 },
				{ "TexcoordOffset", 11 },
				{ "HighDetailRange", 12 },
				{ "FogParam", 13 },
				{ "FogNearColor", 14 },
				{ "FogFarColor", 15 },
				{ "Bones", 16 },
			};

			const auto& lightingPSConstants = ShaderConstants::LightingPS::Get();

			auto& lightingPS = result[static_cast<size_t>(RE::BSShader::Type::Lighting)]
									 [static_cast<size_t>(ShaderClass::Pixel)];

			lightingPS = {
				{ "NumLightNumShadowLight", lightingPSConstants.NumLightNumShadowLight },
				{ "PointLightPosition", lightingPSConstants.PointLightPosition },
				{ "PointLightColor", lightingPSConstants.PointLightColor },
				{ "DirLightDirection", lightingPSConstants.DirLightDirection },
				{ "DirLightColor", lightingPSConstants.DirLightColor },
				{ "DirectionalAmbient", lightingPSConstants.DirectionalAmbient },
				{ "AmbientSpecularTintAndFresnelPower", lightingPSConstants.AmbientSpecularTintAndFresnelPower },
				{ "MaterialData", lightingPSConstants.MaterialData },
				{ "EmitColor", lightingPSConstants.EmitColor },
				{ "AlphaTestRef", lightingPSConstants.AlphaTestRef },
				{ "ShadowLightMaskSelect", lightingPSConstants.ShadowLightMaskSelect },
				{ "VPOSOffset", lightingPSConstants.VPOSOffset },
				{ "ProjectedUVParams", lightingPSConstants.ProjectedUVParams },
				{ "ProjectedUVParams2", lightingPSConstants.ProjectedUVParams2 },
				{ "ProjectedUVParams3", lightingPSConstants.ProjectedUVParams3 },
				{ "SplitDistance", lightingPSConstants.SplitDistance },
				{ "SSRParams", lightingPSConstants.SSRParams },
				{ "WorldMapOverlayParametersPS", lightingPSConstants.WorldMapOverlayParametersPS },
				{ "ShadowSampleParam", lightingPSConstants.ShadowSampleParam },      // VR only
				{ "EndSplitDistances", lightingPSConstants.EndSplitDistances },      // VR only
				{ "StartSplitDistances", lightingPSConstants.StartSplitDistances },  // VR only
				{ "DephBiasParam", lightingPSConstants.DephBiasParam },              // VR only
				{ "ShadowLightParam", lightingPSConstants.ShadowLightParam },        // VR only
				{ "ShadowMapProj", lightingPSConstants.ShadowMapProj },              // VR only
				{ "AmbientColor", lightingPSConstants.AmbientColor },
				{ "FogColor", lightingPSConstants.FogColor },
				{ "ColourOutputClamp", lightingPSConstants.ColourOutputClamp },
				{ "EnvmapData", lightingPSConstants.EnvmapData },
				{ "ParallaxOccData", lightingPSConstants.ParallaxOccData },
				{ "TintColor", lightingPSConstants.TintColor },
				{ "LODTexParams", lightingPSConstants.LODTexParams },
				{ "SpecularColor", lightingPSConstants.SpecularColor },
				{ "SparkleParams", lightingPSConstants.SparkleParams },
				{ "MultiLayerParallaxData", lightingPSConstants.MultiLayerParallaxData },
				{ "LightingEffectParams", lightingPSConstants.LightingEffectParams },
				{ "IBLParams", lightingPSConstants.IBLParams },
				{ "LandscapeTexture1to4IsSnow", lightingPSConstants.LandscapeTexture1to4IsSnow },
				{ "LandscapeTexture5to6IsSnow", lightingPSConstants.LandscapeTexture5to6IsSnow },
				{ "LandscapeTexture1to4IsSpecPower", lightingPSConstants.LandscapeTexture1to4IsSpecPower },
				{ "LandscapeTexture5to6IsSpecPower", lightingPSConstants.LandscapeTexture5to6IsSpecPower },
				{ "SnowRimLightParameters", lightingPSConstants.SnowRimLightParameters },
				{ "CharacterLightParams", lightingPSConstants.CharacterLightParams },
				{ "InvWorldMat", lightingPSConstants.InvWorldMat },            // VR only
				{ "PreviousWorldMat", lightingPSConstants.PreviousWorldMat },  // VR only

				{ "PBRFlags", lightingPSConstants.PBRFlags },
				{ "PBRParams1", lightingPSConstants.PBRParams1 },
				{ "LandscapeTexture2PBRParams", lightingPSConstants.LandscapeTexture2PBRParams },
				{ "LandscapeTexture3PBRParams", lightingPSConstants.LandscapeTexture3PBRParams },
				{ "LandscapeTexture4PBRParams", lightingPSConstants.LandscapeTexture4PBRParams },
				{ "LandscapeTexture5PBRParams", lightingPSConstants.LandscapeTexture5PBRParams },
				{ "LandscapeTexture6PBRParams", lightingPSConstants.LandscapeTexture6PBRParams },
				{ "PBRParams2", lightingPSConstants.PBRParams2 },
				{ "LandscapeTexture1GlintParameters", lightingPSConstants.LandscapeTexture1GlintParameters },
				{ "LandscapeTexture2GlintParameters", lightingPSConstants.LandscapeTexture2GlintParameters },
				{ "LandscapeTexture3GlintParameters", lightingPSConstants.LandscapeTexture3GlintParameters },
				{ "LandscapeTexture4GlintParameters", lightingPSConstants.LandscapeTexture4GlintParameters },
				{ "LandscapeTexture5GlintParameters", lightingPSConstants.LandscapeTexture5GlintParameters },
				{ "LandscapeTexture6GlintParameters", lightingPSConstants.LandscapeTexture6GlintParameters },
			};

			auto& bloodSplatterVS = result[static_cast<size_t>(RE::BSShader::Type::BloodSplatter)]
										  [static_cast<size_t>(ShaderClass::Vertex)];
			bloodSplatterVS = {
				{ "WorldViewProj", 0 },
				{ "LightLoc", 1 },
				{ "Ctrl", 2 },
			};

			auto& bloodSplatterPS = result[static_cast<size_t>(RE::BSShader::Type::BloodSplatter)]
										  [static_cast<size_t>(ShaderClass::Pixel)];
			bloodSplatterPS = {
				{ "Alpha", 0 },
			};

			auto& distantTreeVS = result[static_cast<size_t>(RE::BSShader::Type::DistantTree)]
										[static_cast<size_t>(ShaderClass::Vertex)];

			distantTreeVS = {
				{ "InstanceData", 0 },
				{ "WorldViewProj", 1 },
				{ "World", 2 },
				{ "PreviousWorld", 3 },
				{ "FogParam", 4 },
				{ "FogNearColor", 5 },
				{ "FogFarColor", 6 },
				{ "DiffuseDir", 7 },
				{ "IndexScale", 8 },
			};

			auto& distantTreePS = result[static_cast<size_t>(RE::BSShader::Type::DistantTree)]
										[static_cast<size_t>(ShaderClass::Pixel)];
			distantTreePS = {
				{ "DiffuseColor", 0 },
				{ "AmbientColor", 1 },
			};

			auto& skyVS = result[static_cast<size_t>(RE::BSShader::Type::Sky)]
								[static_cast<size_t>(ShaderClass::Vertex)];
			skyVS = {
				{ "WorldViewProj", 0 },
				{ "World", 1 },
				{ "PreviousWorld", 2 },
				{ "BlendColor", 3 },
				{ "EyePosition", 4 },
				{ "TexCoordOff", 5 },
				{ "VParams", 6 },
			};

			auto& skyPS = result[static_cast<size_t>(RE::BSShader::Type::Sky)]
								[static_cast<size_t>(ShaderClass::Pixel)];
			skyPS = {
				{ "PParams", 0 },
			};

			auto& grassVS = result[static_cast<size_t>(RE::BSShader::Type::Grass)]
								  [static_cast<size_t>(ShaderClass::Vertex)];
			grassVS = {
				{ "WorldViewProj", 0 },
				{ "WorldView", 1 },
				{ "World", 2 },
				{ "PreviousWorld", 3 },
				{ "FogNearColor", 4 },
				{ "WindVector", 5 },
				{ "WindTimer", 6 },
				{ "DirLightDirection", 7 },
				{ "PreviousWindTimer", 8 },
				{ "DirLightColor", 9 },
				{ "AlphaParam1", 10 },
				{ "AmbientColor", 11 },
				{ "AlphaParam2", 12 },
				{ "ScaleMask", 13 },
			};

			if (REL::Module::IsVR()) {
				grassVS.insert({ "Padding", 14 });
			} else {
				grassVS.insert({ "ShadowClampValue", 14 });
			}

			const auto& grassPSConstants = ShaderConstants::GrassPS::Get();

			auto& grassPS = result[static_cast<size_t>(RE::BSShader::Type::Grass)]
								  [static_cast<size_t>(ShaderClass::Pixel)];
			grassPS = {
				{ "PBRFlags", grassPSConstants.PBRFlags },
				{ "PBRParams1", grassPSConstants.PBRParams1 },
				{ "PBRParams2", grassPSConstants.PBRParams2 },
			};

			auto& particleVS = result[static_cast<size_t>(RE::BSShader::Type::Particle)]
									 [static_cast<size_t>(ShaderClass::Vertex)];
			particleVS = {
				{ "WorldViewProj", 0 },
				{ "PrevWorldViewProj", 1 },
				{ "PrecipitationOcclusionWorldViewProj", 2 },
				{ "fVars0", 3 },
				{ "fVars1", 4 },
				{ "fVars2", 5 },
				{ "fVars3", 6 },
				{ "fVars4", 7 },
				{ "Color1", 8 },
				{ "Color2", 9 },
				{ "Color3", 10 },
				{ "Velocity", 11 },
				{ "Acceleration", 12 },
				{ "ScaleAdjust", 13 },
				{ "Wind", 14 },
			};

			auto& particlePS = result[static_cast<size_t>(RE::BSShader::Type::Particle)]
									 [static_cast<size_t>(ShaderClass::Pixel)];
			particlePS = {
				{ "ColorScale", 0 },
				{ "TextureSize", 1 },
			};

			auto& effectVS = result[static_cast<size_t>(RE::BSShader::Type::Effect)]
								   [static_cast<size_t>(ShaderClass::Vertex)];
			effectVS = {
				{ "World", 0 },
				{ "PreviousWorld", 1 },
				{ "Bones", 2 },
				{ "EyePosition", 3 },
				{ "FogParam", 4 },
				{ "FogNearColor", 5 },
				{ "FogFarColor", 6 },
				{ "FalloffData", 7 },
				{ "SoftMateralVSParams", 8 },
				{ "TexcoordOffset", 9 },
				{ "TexcoordOffsetMembrane", 10 },
				{ "SubTexOffset", 11 },
				{ "PosAdjust", 12 },
				{ "MatProj", 13 },
			};

			const auto& effectPSConstants = ShaderConstants::EffectPS::Get();

			auto& effectPS = result[static_cast<size_t>(RE::BSShader::Type::Effect)]
								   [static_cast<size_t>(ShaderClass::Pixel)];
			effectPS = {
				{ "PropertyColor", effectPSConstants.PropertyColor },
				{ "AlphaTestRef", effectPSConstants.AlphaTestRef },
				{ "MembraneRimColor", effectPSConstants.MembraneRimColor },
				{ "MembraneVars", effectPSConstants.MembraneVars },
				{ "PLightPositionX", effectPSConstants.PLightPositionX },
				{ "PLightPositionY", effectPSConstants.PLightPositionY },
				{ "PLightPositionZ", effectPSConstants.PLightPositionZ },
				{ "PLightingRadiusInverseSquared", effectPSConstants.PLightingRadiusInverseSquared },
				{ "PLightColorR", effectPSConstants.PLightColorR },
				{ "PLightColorG", effectPSConstants.PLightColorG },
				{ "PLightColorB", effectPSConstants.PLightColorB },
				{ "DLightColor", effectPSConstants.DLightColor },
				{ "VPOSOffset", effectPSConstants.VPOSOffset },
				{ "CameraDataEffect", effectPSConstants.CameraData },
				{ "FilteringParam", effectPSConstants.FilteringParam },
				{ "BaseColor", effectPSConstants.BaseColor },
				{ "BaseColorScale", effectPSConstants.BaseColorScale },
				{ "LightingInfluence", effectPSConstants.LightingInfluence },

				{ "ExtendedFlags", effectPSConstants.ExtendedFlags },
			};

			auto& waterVS = result[static_cast<size_t>(RE::BSShader::Type::Water)]
								  [static_cast<size_t>(ShaderClass::Vertex)];
			waterVS = {
				{ "WorldViewProj", 0 },
				{ "World", 1 },
				{ "PreviousWorld", 2 },
				{ "QPosAdjust", 3 },
				{ "ObjectUV", 4 },
				{ "NormalsScroll0", 5 },
				{ "NormalsScroll1", 6 },
				{ "NormalsScale", 7 },
				{ "VSFogParam", 8 },
				{ "VSFogNearColor", 9 },
				{ "VSFogFarColor", 10 },
				{ "CellTexCoordOffset", 11 },
			};

			if (!REL::Module::IsVR()) {
				waterVS.insert(
					{
						{ "SubTexOffset", 12 },
						{ "PosAdjust", 13 },
						{ "MatProj", 14 },
					});
			}

			auto& waterPS = result[static_cast<size_t>(RE::BSShader::Type::Water)]
								  [static_cast<size_t>(ShaderClass::Pixel)];
			waterPS = {
				{ "TextureProj", 0 },
				{ "ShallowColor", 1 },
				{ "DeepColor", 2 },
				{ "ReflectionColor", 3 },
				{ "FresnelRI", 4 },
				{ "BlendRadius", 5 },
				{ "PosAdjust", 6 },
				{ "ReflectPlane", 7 },
				{ "CameraDataWater", 8 },
				{ "ProjData", 9 },
				{ "VarAmounts", 10 },
				{ "FogParam", 11 },
				{ "FogNearColor", 12 },
				{ "FogFarColor", 13 },
				{ "SunDir", 14 },
				{ "SunColor", 15 },
				{ "NumLights", 16 },
				{ "LightPos", 17 },
				{ "LightColor", 18 },
				{ "WaterParams", 19 },
				{ "DepthControl", 20 },
				{ "SSRParams", 21 },
				{ "SSRParams2", 22 },
				{ "NormalsAmplitude", 23 },
				{ "VPOSOffset", 24 },
			};

			auto& utilityVS = result[static_cast<size_t>(RE::BSShader::Type::Utility)]
									[static_cast<size_t>(ShaderClass::Vertex)];
			utilityVS = {
				{ "World", 0 },
				{ "TexcoordOffset", 1 },
				{ "EyePos", 2 },
				{ "HighDetailRange", 3 },
				{ "ParabolaParam", 4 },
				{ "ShadowFadeParam", 5 },
				{ "TreeParams", 6 },
				{ "WaterParams", 7 },
				{ "Bones", 8 },
			};

			auto& utilityPS = result[static_cast<size_t>(RE::BSShader::Type::Utility)]
									[static_cast<size_t>(ShaderClass::Pixel)];
			utilityPS = {
				{ "AlphaTestRef", 0 },
				{ "RefractionPower", 1 },
				{ "DebugColor", 2 },
				{ "BaseColor", 3 },
				{ "PropertyColor", 4 },
				{ "FocusShadowMapProj", 5 },
				{ "ShadowMapProj", 6 },
				{ "ShadowSampleParam", 7 },
				{ "ShadowLightParam", 8 },
			};

			if (!REL::Module::IsVR()) {
				utilityPS.insert(
					{
						{ "ShadowFadeParam", 9 },
						{ "VPOSOffset", 10 },
						{ "EndSplitDistances", 11 },
						{ "StartSplitDistances", 12 },
						{ "FocusShadowFadeParam", 13 },
					});
			} else {
				utilityPS.insert(
					{
						{ "StereoClipRects", 9 },  // VR only
						{ "ShadowFadeParam", 10 },
						{ "VPOSOffset", 11 },
						{ "EndSplitDistances", 12 },
						{ "StartSplitDistances", 13 },
						{ "FocusShadowFadeParam", 14 },
					});
			}

			return result;
		}

		static int32_t GetVariableIndex(ShaderClass shaderClass, const RE::BSShader& shader, const char* name)
		{
			if (shader.shaderType == RE::BSShader::Type::ImageSpace) {
				const auto& imagespaceShader = static_cast<const RE::BSImagespaceShader&>(shader);

				if (shaderClass == ShaderClass::Vertex) {
					for (size_t nameIndex = 0; nameIndex < imagespaceShader.vsConstantNames.size();
						++nameIndex) {
						if (std::string_view(imagespaceShader.vsConstantNames[static_cast<uint32_t>(nameIndex)].c_str()) ==
							name) {
							return static_cast<int32_t>(nameIndex);
						}
					}
				} else if (shaderClass == ShaderClass::Pixel || shaderClass == ShaderClass::Compute) {
					for (size_t nameIndex = 0; nameIndex < imagespaceShader.psConstantNames.size(); ++nameIndex) {
						if (std::string_view(imagespaceShader.psConstantNames[static_cast<uint32_t>(nameIndex)].c_str()) == name) {
							return static_cast<int32_t>(nameIndex);
						}
					}
				}
			} else {
				static auto variableNames = GetVariableIndices();

				const auto& names = variableNames[static_cast<size_t>(shader.shaderType.get())]
												 [static_cast<size_t>(shaderClass)];
				auto it = names.find(name);
				if (it != names.cend()) {
					return it->second;
				}
			}
			return -1;
		}

		static std::string MergeDefinesString(std::array<D3D_SHADER_MACRO, 64>& defines, bool a_sort = false)
		{
			std::string result;
			if (a_sort)
				std::sort(std::begin(defines), std::end(defines), [](const D3D_SHADER_MACRO& a, const D3D_SHADER_MACRO& b) {
					return a.Name > b.Name;
				});
			for (const auto& def : defines) {
				if (def.Name != nullptr) {
					result += def.Name;
					if (def.Definition != nullptr && !std::string_view(def.Definition).empty()) {
						result += "=";
						result += def.Definition;
					}
					result += ' ';
				} else {
					if (a_sort)  // sometimes the sort messes up so null entries get interspersed
						continue;
					break;
				}
			}
			return result;
		}

		static void AddAttribute(uint64_t& desc, RE::BSGraphics::Vertex::Attribute attribute)
		{
			desc |= ((1ull << (44 + attribute)) | (1ull << (54 + attribute)) |
					 (0b1111ull << (4 * attribute + 4)));
		}

		template <size_t MaxOffsetsSize>
		static void ReflectConstantBuffers(ID3D11ShaderReflection& reflector,
			std::array<size_t, 3>& bufferSizes,
			std::array<int8_t, MaxOffsetsSize>& constantOffsets,
			uint64_t& vertexDesc,
			ShaderClass shaderClass, uint32_t descriptor, const RE::BSShader& shader)
		{
			D3D11_SHADER_DESC desc;
			if (FAILED(reflector.GetDesc(&desc))) {
				logger::error("Failed to get shader descriptor for {} shader {}::{:X}",
					magic_enum::enum_name(shaderClass), magic_enum::enum_name(shader.shaderType.get()),
					descriptor);
				return;
			}

			if (shaderClass == ShaderClass::Vertex) {
				vertexDesc = 0b1111;
				bool hasTexcoord2 = false;
				bool hasTexcoord3 = false;
				for (uint32_t inputIndex = 0; inputIndex < desc.InputParameters; ++inputIndex) {
					D3D11_SIGNATURE_PARAMETER_DESC inputDesc;
					if (FAILED(reflector.GetInputParameterDesc(inputIndex, &inputDesc))) {
						logger::error(
							"Failed to get input parameter {} descriptor for {} shader {}::{:X}",
							inputIndex, magic_enum::enum_name(shaderClass),
							magic_enum::enum_name(shader.shaderType.get()),
							descriptor);
					} else {
						std::string_view semanticName = inputDesc.SemanticName;
						if (semanticName == "POSITION" && inputDesc.SemanticIndex == 0) {
							AddAttribute(vertexDesc, RE::BSGraphics::Vertex::VA_POSITION);
						} else if (semanticName == "TEXCOORD" &&
								   inputDesc.SemanticIndex == 0) {
							AddAttribute(vertexDesc, RE::BSGraphics::Vertex::VA_TEXCOORD0);
						} else if (semanticName == "TEXCOORD" && inputDesc.SemanticIndex == 1) {
							AddAttribute(vertexDesc, RE::BSGraphics::Vertex::VA_TEXCOORD1);
						} else if (semanticName == "NORMAL" &&
								   inputDesc.SemanticIndex == 0) {
							AddAttribute(vertexDesc, RE::BSGraphics::Vertex::VA_NORMAL);
						} else if (semanticName == "BINORMAL" && inputDesc.SemanticIndex == 0) {
							AddAttribute(vertexDesc, RE::BSGraphics::Vertex::VA_BINORMAL);
						} else if (semanticName == "COLOR" &&
								   inputDesc.SemanticIndex == 0) {
							AddAttribute(vertexDesc, RE::BSGraphics::Vertex::VA_COLOR);
						} else if (semanticName == "BLENDWEIGHT" && inputDesc.SemanticIndex == 0) {
							AddAttribute(vertexDesc, RE::BSGraphics::Vertex::VA_SKINNING);
						} else if (semanticName == "TEXCOORD" && inputDesc.SemanticIndex >= 4 &&
								   inputDesc.SemanticIndex <= 7) {
							AddAttribute(vertexDesc, RE::BSGraphics::Vertex::VA_INSTANCEDATA);
						} else if (semanticName == "TEXCOORD" &&
								   inputDesc.SemanticIndex == 2) {
							hasTexcoord2 = true;
						} else if (semanticName == "TEXCOORD" && inputDesc.SemanticIndex == 3) {
							hasTexcoord3 = true;
						}
					}
				}
				if (hasTexcoord2) {
					if (hasTexcoord3) {
						AddAttribute(vertexDesc, RE::BSGraphics::Vertex::VA_LANDDATA);
					} else {
						AddAttribute(vertexDesc, RE::BSGraphics::Vertex::VA_EYEDATA);
					}
				}
			}

			if (desc.ConstantBuffers <= 0) {
				return;
			}

			auto mapBufferConsts =
				[&](const char* bufferName, size_t& bufferSize) {
					auto bufferReflector = reflector.GetConstantBufferByName(bufferName);
					if (bufferReflector == nullptr) {
						logger::trace("Buffer {} not found for {} shader {}::{:X}",
							bufferName, magic_enum::enum_name(shaderClass),
							magic_enum::enum_name(shader.shaderType.get()),
							descriptor);
						return;
					}

					D3D11_SHADER_BUFFER_DESC bufferDesc;
					if (FAILED(bufferReflector->GetDesc(&bufferDesc))) {
						logger::trace("Failed to get buffer {} descriptor for {} shader {}::{:X}",
							bufferName, magic_enum::enum_name(shaderClass),
							magic_enum::enum_name(shader.shaderType.get()),
							descriptor);
						return;
					}

					for (uint32_t i = 0; i < bufferDesc.Variables; i++) {
						ID3D11ShaderReflectionVariable* var = bufferReflector->GetVariableByIndex(i);

						D3D11_SHADER_VARIABLE_DESC varDesc;
						if (FAILED(var->GetDesc(&varDesc))) {
							logger::trace("Failed to get variable descriptor for {} shader {}::{:X}",
								magic_enum::enum_name(shaderClass), magic_enum::enum_name(shader.shaderType.get()),
								descriptor);
							continue;
						}

						const auto variableIndex =
							GetVariableIndex(shaderClass, shader, varDesc.Name);
						const bool variableFound = variableIndex != -1;
						if (variableFound) {
							constantOffsets[variableIndex] = (int8_t)(varDesc.StartOffset / 4);
						} else {
							logger::trace("Unknown variable name {} in {} shader {}::{:X}",
								varDesc.Name, magic_enum::enum_name(shaderClass),
								magic_enum::enum_name(shader.shaderType.get()),
								descriptor);
						}

						if (shader.shaderType == RE::BSShader::Type::ImageSpace) {
							D3D11_SHADER_TYPE_DESC varTypeDesc;
							var->GetType()->GetDesc(&varTypeDesc);
							if (varTypeDesc.Elements > 0) {
								if (!variableFound) {
									const std::string arrayName =
										std::format("{}[{}]", varDesc.Name, varTypeDesc.Elements);
									const auto variableArrayIndex =
										GetVariableIndex(shaderClass, shader, arrayName.c_str());
									if (variableArrayIndex != -1) {
										constantOffsets[variableArrayIndex] = static_cast<int8_t>(varDesc.StartOffset / 4);
									} else {
										logger::debug("Unknown variable name {} in {} shader {}::{:X}",
											arrayName, magic_enum::enum_name(shaderClass),
											magic_enum::enum_name(shader.shaderType.get()), descriptor);
									}
								} else {
									const auto elementSize = varDesc.Size / varTypeDesc.Elements;
									for (uint32_t arrayIndex = 1; arrayIndex < varTypeDesc.Elements;
										++arrayIndex) {
										const std::string varName =
											std::format("{}[{}]", varDesc.Name, arrayIndex);
										const auto variableArrayElementIndex =
											GetVariableIndex(shaderClass, shader, varName.c_str());
										if (variableArrayElementIndex != -1) {
											constantOffsets[variableArrayElementIndex] =
												static_cast<int8_t>((varDesc.StartOffset + elementSize * arrayIndex) / 4);
										} else {
											logger::debug(
												"Unknown variable name {} in {} shader {}::{:X}", varName,
												magic_enum::enum_name(shaderClass),
												magic_enum::enum_name(shader.shaderType.get()),
												descriptor);
										}
									}
								}
							}
						}
					}

					bufferSize = ((bufferDesc.Size + 15) & ~15) / 16;
				};

			mapBufferConsts("PerTechnique", bufferSizes[0]);
			mapBufferConsts("PerMaterial", bufferSizes[1]);
			mapBufferConsts("PerGeometry", bufferSizes[2]);
		}

		/**
		 * @brief (46j) Disk-cache file of one shader: `<descriptor>-<inputs hash>`, where the hash covers every define,
		 * the flags and the compiler (see DiskInputsHash). A shader whose defines changed (a C++ mapping change, a
		 * setting-driven define, VR, Developer Mode) therefore never reuses an old file.
		 */
		static std::wstring GetDiskPath(const std::string_view& name, uint32_t descriptor, ShaderClass shaderClass, uint64_t inputsHash)
		{
			const std::wstring directory(name.begin(), name.end());
			switch (shaderClass) {
			case ShaderClass::Pixel:
				return std::format(L"Data/ShaderCache/{}/{:X}-{:016X}.pso", directory, descriptor, inputsHash);
			case ShaderClass::Vertex:
				return std::format(L"Data/ShaderCache/{}/{:X}-{:016X}.vso", directory, descriptor, inputsHash);
			case ShaderClass::Compute:
				return std::format(L"Data/ShaderCache/{}/{:X}-{:016X}.cso", directory, descriptor, inputsHash);
			}
			return {};
		}

		static std::string GetShaderString(ShaderClass shaderClass, const RE::BSShader& shader, uint32_t descriptor, bool hashkey)
		{
			auto sourceShaderFile = shader.fxpFilename;
			std::array<D3D_SHADER_MACRO, 64> defines{};
			SIE::SShaderCache::GetShaderDefines(shader, descriptor, std::span{ defines });
			std::string result;
			if (hashkey)  // generate hashkey so don't include descriptor
				result = fmt::format("{}:{}:{}", sourceShaderFile, magic_enum::enum_name(shaderClass), SIE::SShaderCache::MergeDefinesString(defines, true));
			else
				result = fmt::format("{}:{}:{:X}:{}", sourceShaderFile, magic_enum::enum_name(shaderClass), descriptor, SIE::SShaderCache::MergeDefinesString(defines, true));
			return result;
		}

		std::optional<RE::BSShader::Type> TypeOfShaderFile(std::string_view a_file)
		{
			if (a_file == "RunGrass")
				return RE::BSShader::Type::Grass;
			if (a_file.starts_with("IS") || a_file == "ReflectionsRayTracing")
				return RE::BSShader::Type::ImageSpace;
			return magic_enum::enum_cast<RE::BSShader::Type>(a_file, magic_enum::case_insensitive);
		}

		std::string GetTypeFromShaderString(const std::string& a_key)
		{
			std::string type = "";
			std::string::size_type pos = a_key.find(':');
			if (pos != std::string::npos)
				type = a_key.substr(0, pos);
			if (const auto known = TypeOfShaderFile(type))
				return std::string(magic_enum::enum_name(*known));  // (54o) the one file -> type map
			return type;
		}

		/** @brief True only for a whole DXBC container, so a torn or corrupt cache file never reaches CreateXShader. (#2808) */
		static bool IsIntactDxbc(ID3DBlob* blob)
		{
			constexpr size_t kHeaderSize = 32;
			constexpr size_t kTotalSizeOffset = 24;
			if (!blob || blob->GetBufferSize() < kHeaderSize)
				return false;
			const auto* bytes = static_cast<const uint8_t*>(blob->GetBufferPointer());
			uint32_t totalSize = 0;
			std::memcpy(&totalSize, bytes + kTotalSizeOffset, sizeof(totalSize));
			return std::memcmp(bytes, "DXBC", 4) == 0 && totalSize == blob->GetBufferSize();
		}

		winrt::com_ptr<ID3DBlob> ReadIntactBlob(const std::wstring& diskPath)
		{
			winrt::com_ptr<ID3DBlob> blob;
			if (FAILED(D3DReadFileToBlob(diskPath.c_str(), blob.put())))
				return nullptr;
			if (IsIntactDxbc(blob.get()))
				return blob;
			logger::warn("Discarding corrupt cached shader {}", Util::WStringToString(diskPath));
			std::error_code ec;
			std::filesystem::remove(diskPath, ec);
			return nullptr;
		}

		bool WriteBlobAtomic(const std::wstring& diskPath, ID3DBlob* blob)
		{
			// A temp name per call (#2848): two compiles of one key (two threads, or two game instances) must not
			// write or delete each other's temp file. Both renames carry the same bytes, so either may win.
			static std::atomic<uint32_t> tempCounter{ 0 };
			const std::wstring tempPath = std::format(L"{}.{}-{}-{}.tmp", diskPath, GetCurrentProcessId(), GetCurrentThreadId(),
				tempCounter.fetch_add(1, std::memory_order_relaxed));
			std::error_code ec;
			if (SUCCEEDED(D3DWriteBlobToFile(blob, tempPath.c_str(), true))) {
				std::filesystem::rename(tempPath, diskPath, ec);
				if (!ec)
					return true;
			}
			std::filesystem::remove(tempPath, ec);
			return false;
		}

		/** @brief Shares one compile between tasks with identical preprocessed code and compile inputs. (#2836) */
		static Util::CompileDedupe::Registry& GetCompileDedupe()
		{
			static Util::CompileDedupe::Registry registry;
			return registry;
		}

		/** @brief Directory of the persistent content store inside the disk cache. (#2840) */
		static const std::filesystem::path& ContentStorePath()
		{
			static const std::filesystem::path path = std::filesystem::path(L"Data/ShaderCache") / Util::ShaderContentStore::kDirName;
			return path;
		}

		static uint64_t ContentStoreMaxBytes()
		{
			return static_cast<uint64_t>(globals::state->contentStoreMaxMB.load(std::memory_order_relaxed)) << 20;
		}

		/**
		 * @brief Link timestamp, image size and checksum of the loaded d3dcompiler, read from its PE header in memory,
		 * so a compiler update cannot reuse bytecode the old one built. Empty if the module cannot be identified.
		 */
		static const std::string& GetCompilerIdentity()
		{
			static const std::string identity = []() -> std::string {
				const HMODULE module = GetModuleHandleW(L"d3dcompiler_47.dll");
				if (!module)
					return {};
				const auto* base = reinterpret_cast<const std::byte*>(module);
				const auto* dosHeader = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
				if (dosHeader->e_magic != IMAGE_DOS_SIGNATURE)
					return {};
				const auto* ntHeaders = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dosHeader->e_lfanew);
				if (ntHeaders->Signature != IMAGE_NT_SIGNATURE)
					return {};
				return std::format("{:08x}:{:08x}:{:08x}", ntHeaders->FileHeader.TimeDateStamp, ntHeaders->OptionalHeader.SizeOfImage, ntHeaders->OptionalHeader.CheckSum);
			}();
			return identity;
		}

		/**
		 * @brief Store key for a dedupe key.
		 * The dedupe key only has to be unique within a session; stored blobs outlive the session, so the key
		 * also covers the compiler, Developer Mode (unstripped debug blobs) and a schema version.
		 * Bump the schema when how a blob is produced changes (strip flags, post-processing).
		 */
		static Util::ContentHash::Hash128 StoreKey(const Util::ContentHash::Hash128& a_key)
		{
			static constexpr std::string_view kSchema = "cs-fork-store-v1";
			const auto context = std::format("{}|{}|{}", kSchema, GetCompilerIdentity(), globals::state->IsDeveloperMode() ? "dev" : "release");
			return Util::ContentHash::CombineHashes(a_key, Util::ContentHash::HashString(context));
		}

		/** @brief The full define list a shader compiles with: class, Developer Mode, VR, user defines, then the descriptor's own. */
		static void BuildCompileDefines(ShaderClass a_class, const RE::BSShader& a_shader, uint32_t a_descriptor, std::array<D3D_SHADER_MACRO, 64>& a_defines)
		{
			size_t lastIndex = 0;
			if (a_class == ShaderClass::Vertex) {
				a_defines[lastIndex++] = { "VSHADER", nullptr };
			} else if (a_class == ShaderClass::Pixel) {
				a_defines[lastIndex++] = { "PSHADER", nullptr };
			} else if (a_class == ShaderClass::Compute) {
				a_defines[lastIndex++] = { "CSHADER", nullptr };
			}
			if (globals::state->IsDeveloperMode()) {
				a_defines[lastIndex++] = { "D3DCOMPILE_SKIP_OPTIMIZATION", nullptr };
				a_defines[lastIndex++] = { "D3DCOMPILE_DEBUG", nullptr };
			}
			if (REL::Module::IsVR())
				a_defines[lastIndex++] = { "VR", nullptr };
			auto shaderDefines = globals::state->GetDefines();
			for (const auto& [name, definition] : *shaderDefines)
				a_defines[lastIndex++] = { name.c_str(), definition.c_str() };
			if (globals::state->llfDebugDefine.load(std::memory_order_relaxed))  // (54o) Light Limit Fix's visualisation: engine shaders only
				a_defines[lastIndex++] = { "LLFDEBUG", nullptr };
			a_defines[lastIndex] = { nullptr, nullptr };  // do final entry
			GetShaderDefines(a_shader, a_descriptor, std::span{ a_defines }.subspan(lastIndex));
		}

		/**
		 * @brief Compile flags; release disk-cache compiles skip fxc's validation pass on its own output (44j, upstream).
		 * (52c, upstream #3196) Lighting pixel shaders skip fxc's optimization while the setting is on (default). The flags
		 * feed the disk-cache file name, the dedupe and the content-store keys, so /O3 and /Od blobs never mix and coexist on disk.
		 */
		static uint32_t GetCompileFlags(bool a_useDiskCache, ShaderClass a_class, RE::BSShader::Type a_type)
		{
			const bool developerMode = globals::state->IsDeveloperMode();
			uint32_t flags = !developerMode ? D3DCOMPILE_OPTIMIZATION_LEVEL3 : D3DCOMPILE_DEBUG;
			if (globals::state->lightingPSSkipOptimization.load(std::memory_order_relaxed) &&
				Util::ShaderCompileFlags::SkipsOptimization(
					a_class == ShaderClass::Pixel && a_type == RE::BSShader::Type::Lighting, developerMode,
					(flags & D3DCOMPILE_PARTIAL_PRECISION) != 0, (flags & D3DCOMPILE_AVOID_FLOW_CONTROL) != 0)) {
				flags = (flags & ~D3DCOMPILE_OPTIMIZATION_LEVEL3) | D3DCOMPILE_SKIP_OPTIMIZATION;
			}
			if (a_useDiskCache && !developerMode)
				flags |= D3DCOMPILE_SKIP_VALIDATION;
			return flags;
		}

		/**
		 * @brief (46j) Hash of everything besides the source that decides a blob: every define (name and value, in
		 * order), the profile, the flags and the compiler. Zero when hashing failed; the caller then skips the disk cache.
		 */
		static uint64_t DiskInputsHash(ShaderClass a_class, const D3D_SHADER_MACRO* a_defines, uint32_t a_flags)
		{
			Util::ContentHash::Sha256 sha;
			sha.UpdateField("cs-fork-disk-v1");
			sha.UpdateField(GetShaderProfile(a_class));
			sha.UpdateField(std::format("{:X}", a_flags));
			sha.UpdateField(GetCompilerIdentity());
			for (const auto* define = a_defines; define && define->Name; ++define) {
				sha.UpdateField(define->Name);
				sha.UpdateField(define->Definition ? "=" : "-");
				sha.UpdateField(define->Definition ? define->Definition : "");
			}
			const auto hash = sha.Finish128();
			return hash.high ^ hash.low;
		}

		/** @brief Disk-cache file for these compile inputs, or empty when they cannot be hashed. */
		static std::wstring GetDiskPathForInputs(const std::string_view& a_name, uint32_t a_descriptor, ShaderClass a_class, const D3D_SHADER_MACRO* a_defines, uint32_t a_flags)
		{
			const auto inputsHash = DiskInputsHash(a_class, a_defines, a_flags);
			return inputsHash ? GetDiskPath(a_name, a_descriptor, a_class, inputsHash) : std::wstring{};
		}

		std::wstring GetDiskCachePath(ShaderClass shaderClass, const RE::BSShader& shader, uint32_t descriptor)
		{
			if (!ResolveImageSpaceDescriptor(shader, descriptor))
				return {};
			std::array<D3D_SHADER_MACRO, 64> defines{};
			BuildCompileDefines(shaderClass, shader, descriptor, defines);
			return GetDiskPathForInputs(shader.fxpFilename, descriptor, shaderClass, defines.data(), GetCompileFlags(true, shaderClass, shader.shaderType.get()));
		}

		static uint64_t ElapsedNs(std::chrono::steady_clock::time_point a_start)
		{
			return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - a_start).count());
		}

		/**
		 * @brief (46j) Per-type invalidation of the disk cache.
		 *
		 * Every type directory (Data/ShaderCache/<fxpFilename>) holds a stamp listing the source files its blobs were
		 * built from, each with the fingerprint of its include closure. At startup a directory is kept only when every
		 * listed source still has the same fingerprint; anything else (no stamp, unreadable source, changed closure)
		 * deletes the directory. The closure comes from a textual scan of #include lines that ignores #if, and resolves
		 * each include at every place the include handlers may look, so it can only be larger than what a compile
		 * reads. An include found nowhere is hashed as missing, so the file appearing later also counts as a change.
		 *
		 * Fingerprints are computed once per session and kept (a startup snapshot): a stamp written later in the
		 * session still describes the sources as they were at startup, so a mid-session edit can only cause an extra
		 * invalidation on the next launch, never a stale hit.
		 */
		namespace SourceStamps
		{
			constexpr std::string_view kStampHeader = "cs-source-stamp-v1";
			constexpr std::wstring_view kStampName = L"Sources.stamp";
			constexpr std::wstring_view kCompileShaderDir = L"CompileShader";

			static const std::filesystem::path& ShaderRoot()
			{
				static const std::filesystem::path root(L"Data/Shaders");
				return root;
			}

			static const std::filesystem::path& CacheRoot()
			{
				static const std::filesystem::path root(L"Data/ShaderCache");
				return root;
			}

			/** @brief Normalised, lower-case, forward-slash UTF-8 path: one key per file however it was spelled. */
			static std::string PathKey(const std::filesystem::path& a_path)
			{
				auto key = Util::WStringToString(a_path.lexically_normal().generic_wstring());
				std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
				return key;
			}

			struct FileInfo
			{
				bool readable = false;
				std::array<uint8_t, 32> digest{};
				std::vector<std::string> includes;  ///< An empty name marks an include the scan cannot resolve (e.g. a macro).
			};

			static std::mutex fingerprintMutex;                                // guards the three maps below
			static std::unordered_map<std::string, FileInfo> fileInfos;        // file key -> contents digest and includes
			static std::unordered_map<std::string, bool> fileExists;           // file key -> is a regular file
			static std::unordered_map<std::string, std::string> fingerprints;  // source key -> closure fingerprint ("" = unavailable)

			static std::mutex stampMutex;                                                            // guards stampedDirs
			static std::unordered_map<std::string, std::map<std::string, std::string>> stampedDirs;  // dir key -> source key -> fingerprint, as on disk

			/** @brief Names of every `#include "..."` / `#include <...>` line; conditionals are ignored on purpose. */
			static std::vector<std::string> ParseIncludes(std::string_view a_text)
			{
				std::vector<std::string> result;
				size_t pos = 0;
				while (pos < a_text.size()) {
					size_t end = a_text.find('\n', pos);
					if (end == std::string_view::npos)
						end = a_text.size();
					const auto line = a_text.substr(pos, end - pos);
					pos = end + 1;
					size_t i = 0;
					const auto skipSpace = [&] {
						while (i < line.size() && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r'))
							++i;
					};
					skipSpace();
					if (i >= line.size() || line[i] != '#')
						continue;
					++i;
					skipSpace();
					if (line.substr(i, 7) != "include")
						continue;
					i += 7;
					if (i < line.size() && (std::isalnum(static_cast<unsigned char>(line[i])) || line[i] == '_'))
						continue;  // another directive that starts with "include"
					skipSpace();
					const char open = i < line.size() ? line[i] : '\0';
					const char close = open == '"' ? '"' : (open == '<' ? '>' : '\0');
					const auto stop = close ? line.find(close, i + 1) : std::string_view::npos;
					if (stop == std::string_view::npos || stop == i + 1)
						result.emplace_back();  // not a plain file name: the closure cannot be known
					else
						result.emplace_back(line.substr(i + 1, stop - i - 1));
				}
				return result;
			}

			/** @brief Reads and digests one file once per session. Caller holds fingerprintMutex. */
			static const FileInfo& LoadFileInfo(const std::filesystem::path& a_path, const std::string& a_key)
			{
				auto [it, inserted] = fileInfos.try_emplace(a_key);
				if (inserted) {
					std::ifstream ifs(a_path, std::ios::binary);
					if (ifs) {
						const std::string contents((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
						if (!ifs.bad()) {
							Util::ContentHash::Sha256 sha;
							sha.Update(contents);
							if (sha.Finish(it->second.digest)) {
								it->second.readable = true;
								it->second.includes = ParseIncludes(contents);
							}
						}
					}
				}
				return it->second;
			}

			/** @brief Caller holds fingerprintMutex. */
			static bool IsFile(const std::filesystem::path& a_path, const std::string& a_key)
			{
				auto [it, inserted] = fileExists.try_emplace(a_key, false);
				if (inserted) {
					std::error_code ec;
					it->second = std::filesystem::is_regular_file(a_path, ec);
				}
				return it->second;
			}

			/** @brief "<file count>:<sha256>" over the include closure of a source, or empty when it cannot be determined. Caller holds fingerprintMutex. */
			static std::string ComputeClosureFingerprint(const std::filesystem::path& a_source)
			{
				try {
					if (!IsFile(a_source, PathKey(a_source)))
						return {};
					std::map<std::string, const FileInfo*> files;  // sorted, so the hash does not depend on traversal order
					std::set<std::string> missing;
					std::vector<std::filesystem::path> pending{ a_source };
					while (!pending.empty()) {
						const auto path = std::move(pending.back());
						pending.pop_back();
						const auto key = PathKey(path);
						if (files.contains(key))
							continue;
						const auto& info = LoadFileInfo(path, key);
						if (!info.readable)
							return {};
						files.emplace(key, &info);
						const auto parentDir = path.parent_path();
						for (const auto& name : info.includes) {
							if (name.empty())
								return {};
							const std::filesystem::path includePath(name);
							std::vector<std::filesystem::path> candidates;
							if (includePath.is_absolute()) {
								candidates.push_back(includePath);
							} else {
								// Every place ShaderIncludeHandler or D3D_COMPILE_STANDARD_FILE_INCLUDE may look.
								candidates.push_back(ShaderRoot() / includePath);
								candidates.push_back(parentDir / includePath);
								candidates.push_back(includePath);
							}
							bool found = false;
							for (auto& candidate : candidates) {
								const auto candidateKey = PathKey(candidate);
								if (!IsFile(candidate, candidateKey))
									continue;
								found = true;
								if (!files.contains(candidateKey))
									pending.push_back(std::move(candidate));
							}
							if (!found)
								missing.insert(PathKey(parentDir) + "|" + PathKey(includePath));
						}
					}
					Util::ContentHash::Sha256 sha;
					sha.UpdateField("cs-source-closure-v1");
					for (const auto& [key, info] : files) {
						sha.UpdateField(key);
						sha.Update(info->digest.data(), info->digest.size());
					}
					for (const auto& entry : missing) {
						sha.UpdateField("missing");
						sha.UpdateField(entry);
					}
					std::array<uint8_t, 32> digest{};
					if (!sha.Finish(digest))
						return {};
					std::string hex;
					hex.reserve(digest.size() * 2);
					for (const auto byte : digest)
						hex += std::format("{:02x}", byte);
					return std::format("{}:{}", files.size(), hex);
				} catch (...) {
					return {};
				}
			}

			/** @brief The session's fingerprint of a source's include closure (computed on first use, then kept). */
			static std::string GetSourceFingerprint(const std::filesystem::path& a_source)
			{
				std::scoped_lock lock(fingerprintMutex);
				const auto key = PathKey(a_source);
				if (const auto it = fingerprints.find(key); it != fingerprints.end())
					return it->second;
				auto fingerprint = ComputeClosureFingerprint(a_source);
				fingerprints.emplace(key, fingerprint);
				return fingerprint;
			}

			/** @brief Fingerprints every top-level shader source now, so later stamps describe the files as they were at startup. */
			static size_t SnapshotSources()
			{
				std::vector<std::filesystem::path> sources;
				std::error_code ec;
				for (std::filesystem::directory_iterator it(ShaderRoot(), ec), end; !ec && it != end; it.increment(ec)) {
					auto extension = it->path().extension().wstring();
					std::transform(extension.begin(), extension.end(), extension.begin(), ::towlower);
					if (extension == L".hlsl" && it->is_regular_file(ec))
						sources.push_back(ShaderRoot() / it->path().filename());
				}
				for (const auto& source : sources)
					GetSourceFingerprint(source);
				std::scoped_lock lock(fingerprintMutex);
				return fileInfos.size();
			}

			static bool ReadStamp(const std::filesystem::path& a_dir, std::map<std::string, std::string>& a_sources)
			{
				std::ifstream ifs(a_dir / kStampName, std::ios::binary);
				if (!ifs)
					return false;
				const auto trim = [](std::string& line) {
					while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
						line.pop_back();
				};
				std::string line;
				if (!std::getline(ifs, line))
					return false;
				trim(line);
				if (line != kStampHeader)
					return false;
				while (std::getline(ifs, line)) {
					trim(line);
					if (line.empty())
						continue;
					const auto tab = line.find('\t');
					if (tab == std::string::npos || tab == 0 || tab + 1 >= line.size())
						return false;
					a_sources[line.substr(tab + 1)] = line.substr(0, tab);
				}
				return !a_sources.empty();
			}

			static bool WriteStamp(const std::filesystem::path& a_dir, const std::map<std::string, std::string>& a_sources)
			{
				std::string text(kStampHeader);
				text += '\n';
				for (const auto& [source, fingerprint] : a_sources)
					text += std::format("{}\t{}\n", fingerprint, source);
				const auto stampPath = a_dir / kStampName;
				const auto tempPath = a_dir / std::format(L"{}.{}-{}.tmp", kStampName, GetCurrentProcessId(), GetCurrentThreadId());
				std::error_code ec;
				{
					std::ofstream ofs(tempPath, std::ios::binary | std::ios::trunc);
					if (!ofs || !ofs.write(text.data(), static_cast<std::streamsize>(text.size()))) {
						ofs.close();
						std::filesystem::remove(tempPath, ec);
						return false;
					}
				}
				std::filesystem::rename(tempPath, stampPath, ec);
				if (ec) {
					std::filesystem::remove(tempPath, ec);
					return false;
				}
				return true;
			}

			/**
			 * @brief Makes sure the type directory's stamp lists this source before a blob built from it is written.
			 * @return false when the source cannot be fingerprinted or the stamp cannot be written: the blob must not be cached.
			 */
			static bool EnsureStamp(const std::string_view& a_dirName, const std::filesystem::path& a_source)
			{
				std::scoped_lock lock(stampMutex);
				const auto dir = CacheRoot() / std::wstring(a_dirName.begin(), a_dirName.end());
				auto& sources = stampedDirs[PathKey(dir)];
				const auto sourceKey = PathKey(a_source);
				if (sources.contains(sourceKey))
					return true;
				const auto fingerprint = GetSourceFingerprint(a_source);
				if (fingerprint.empty())
					return false;
				std::error_code ec;
				std::filesystem::create_directories(dir, ec);
				auto updated = sources;
				updated[sourceKey] = fingerprint;
				if (!WriteStamp(dir, updated))
					return false;
				sources = std::move(updated);
				return true;
			}

			/** @brief Forgets which directories carry a stamp; call after deleting type directories. */
			static void ForgetStamps()
			{
				std::scoped_lock lock(stampMutex);
				stampedDirs.clear();
			}

			/** @brief Counts blobs in a type directory and removes temp files a crash left behind. */
			static size_t CountBlobs(const std::filesystem::path& a_dir)
			{
				size_t blobs = 0;
				std::error_code ec;
				for (std::filesystem::directory_iterator it(a_dir, ec), end; !ec && it != end; it.increment(ec)) {
					std::error_code fileError;
					if (!it->is_regular_file(fileError))
						continue;
					auto extension = it->path().extension().wstring();
					std::transform(extension.begin(), extension.end(), extension.begin(), ::towlower);
					if (extension == L".tmp") {
						std::filesystem::remove(it->path(), fileError);
						continue;
					}
					if (extension == L".pso" || extension == L".vso" || extension == L".cso")
						++blobs;
				}
				return blobs;
			}

			/// (V0) This session's start for the CompileShader retention rule, taken before any entry is used (ValidateDiskCache).
			static std::atomic<Util::CompileShaderRetention::Ticks> compileShaderSessionStart{ 0 };
			/// (V0) CompileShader cache hits this session whose time could not be renewed (D3D.cpp): such a session is not counted.
			static std::atomic<uint32_t> compileShaderRenewFailures{ 0 };

			static std::filesystem::path CompileShaderDir() { return CacheRoot() / kCompileShaderDir; }

			/** @brief (V0) Applies the CompileShader folder's one retention rule once per session; logs one line. */
			static void ApplyCompileShaderRetention(const std::filesystem::path& a_dir, const std::string& a_displayName)
			{
				namespace R = Util::CompileShaderRetention;
				const auto result = R::Apply(a_dir, compileShaderSessionStart.load());
				logger::info("Disk cache [{}]: {} shaders, {} MB; {} complete starts on record; dropped {} shaders ({} MB) none of the last {} complete starts used{}",
					a_displayName, result.entries, result.bytes >> 20, result.starts, result.dropped, result.droppedBytes >> 20, R::kUnusedStarts,
					result.starts < R::kUnusedStarts ? " (too few on record: nothing dropped)" :
					result.clockBehind               ? " (the clock is behind the record: nothing dropped)" :
													   "");
				if (result.bytes - result.droppedBytes > R::kWarnBytes)
					logger::warn("Disk cache [{}]: {} MB, more than {} MB; nothing is dropped for size", a_displayName,
						(result.bytes - result.droppedBytes) >> 20, R::kWarnBytes >> 20);
			}

			/** @brief Keeps or drops every type directory on its own; logs one line per directory. */
			static void ValidateTypeDirectories()
			{
				std::error_code ec;
				std::vector<std::filesystem::path> dirs;
				for (std::filesystem::directory_iterator it(CacheRoot(), ec), end; !ec && it != end; it.increment(ec)) {
					std::error_code dirError;
					if (it->is_directory(dirError))
						dirs.push_back(CacheRoot() / it->path().filename());
				}
				size_t keptDirs = 0, keptBlobs = 0, droppedDirs = 0, droppedBlobs = 0;
				for (const auto& dir : dirs) {
					const auto dirName = dir.filename().wstring();
					const auto displayName = Util::WStringToString(dirName);
					if (dirName == Util::ShaderContentStore::kDirName)
						continue;
					if (dirName == kCompileShaderDir) {
						// (V0) Entries are keyed by their own preprocessed source, so they stay valid. No size limit: the folder's one
						// retention rule (Util::CompileShaderRetention) drops only the entries none of the last three complete starts used.
						CountBlobs(dir);  // the temp files a crash left behind
						ApplyCompileShaderRetention(dir, displayName);
						continue;
					}
					const auto blobs = CountBlobs(dir);
					std::map<std::string, std::string> recorded;
					std::string reason;
					if (!ReadStamp(dir, recorded)) {
						reason = "no source record";
					} else {
						for (const auto& [source, fingerprint] : recorded) {
							const auto current = GetSourceFingerprint(std::filesystem::path(source));
							if (current.empty()) {
								reason = std::format("cannot fingerprint {}", source);
								break;
							}
							if (current != fingerprint) {
								reason = std::format("{} or its includes changed", source);
								break;
							}
						}
					}
					if (reason.empty()) {
						{
							std::scoped_lock lock(stampMutex);
							stampedDirs[PathKey(dir)] = std::move(recorded);
						}
						++keptDirs;
						keptBlobs += blobs;
						logger::info("Disk cache [{}]: kept {} shaders", displayName, blobs);
					} else {
						std::error_code removeError;
						std::filesystem::remove_all(dir, removeError);
						if (removeError)
							logger::warn("Disk cache [{}]: failed to delete: {}", displayName, removeError.message());
						++droppedDirs;
						droppedBlobs += blobs;
						logger::info("Disk cache [{}]: invalidated {} shaders ({})", displayName, blobs, reason);
					}
				}
				logger::info("Disk cache: kept {} shaders in {} type folders, invalidated {} shaders in {} type folders", keptBlobs, keptDirs, droppedBlobs, droppedDirs);
			}
		}

		/** @brief Absolute store path as UTF-8, for logs and the menu; `path::string()` throws on characters outside the ANSI code page. */
		static std::string ContentStoreDisplayPath()
		{
			std::error_code ec;
			const auto absolute = std::filesystem::absolute(ContentStorePath(), ec);
			return Util::WStringToString((ec ? ContentStorePath() : absolute).wstring());
		}

		/** @brief The store once it has been opened, whether or not the setting is still on. */
		static std::atomic<Util::ShaderContentStore::Store*> g_openedContentStore{ nullptr };

		/** @brief The persistent content store, or null while the setting is off or the compiler cannot be identified. Opened on first use. */
		static Util::ShaderContentStore::Store* GetContentStore()
		{
			if (!globals::state->enableContentStore.load(std::memory_order_relaxed))
				return nullptr;
			if (GetCompilerIdentity().empty()) {
				static std::once_flag warned;
				std::call_once(warned, [] { logger::warn("Shader content store disabled: could not identify d3dcompiler_47.dll"); });
				return nullptr;
			}
			// Function-local static: initialised exactly once even when several compile workers get here together.
			static Util::ShaderContentStore::Store& store = []() -> Util::ShaderContentStore::Store& {
				static Util::ShaderContentStore::Store created(ContentStorePath(), ContentStoreMaxBytes());
				// Before any Put, so unfinished writes from an earlier session can be removed in the same walk.
				Util::ShaderContentStore::Usage usage;
				const auto trimmed = created.Trim(ContentStoreMaxBytes(), true, &usage);
				logger::info("Shader content store: {} blobs, {} MB at {}, trimmed {} entries", usage.blobs, usage.bytes >> 20, ContentStoreDisplayPath(), trimmed);
				g_openedContentStore = &created;
				return created;
			}();
			// The limit can change after the store opened (slider, settings reload).
			store.SetMaxBytes(ContentStoreMaxBytes());
			return &store;
		}

		/** @brief An intact stored blob for this key, or null on a miss. A corrupt entry is deleted. */
		static winrt::com_ptr<ID3DBlob> ReadStoredBlob(const Util::ShaderContentStore::Store& a_store, const Util::ContentHash::Hash128& a_key)
		{
			const auto storeKey = StoreKey(a_key);
			const auto path = a_store.PathFor(storeKey);
			std::error_code ec;
			if (!std::filesystem::exists(path, ec))
				return nullptr;
			auto blob = ReadIntactBlob(path.wstring());
			if (blob)
				a_store.Touch(storeKey);
			return blob;
		}

		/** @brief What preprocessing a task and joining any identical compile produced. */
		struct SharedCompile
		{
			ID3DBlob* blob = nullptr;                           ///< A finished blob for identical code (owned reference).
			std::optional<Util::CompileDedupe::Ticket> ticket;  ///< Set when this task must compile.
			std::optional<Util::ContentHash::Hash128> key;      ///< The dedupe key; set when preprocessing and hashing succeeded.
			std::string source;                                 ///< The preprocessed code the key was built from; empty if preprocessing failed.
			bool compileFailed = false;                         ///< An identical compile already failed; skip compiling.
			bool fromStore = false;                             ///< `blob` came from the persistent content store.
			uint64_t preprocessNs = 0;                          ///< (46j, B0) source read, preprocess and key hashing
			uint64_t waitNs = 0;                                ///< (46j, B0) joining an identical compile from this session
			uint64_t storeNs = 0;                               ///< (46j, B0) content-store lookup
		};

		/**
		 * @brief Preprocesses the shader with its real defines, then joins an identical compile from this session
		 * or restores a stored blob. On any preprocessing problem it returns an empty result and the caller compiles
		 * from file exactly as before 44j.
		 */
		static SharedCompile AcquireSharedCompile(ShaderClass a_class, const std::wstring& a_path, const std::string& a_pathString,
			const D3D_SHADER_MACRO* a_defines, uint32_t a_flags)
		{
			SharedCompile result;
			const auto preprocessStart = std::chrono::steady_clock::now();
			std::string source;
			{
				std::ifstream sourceFile(a_path, std::ios::binary);
				if (!sourceFile)
					return result;
				source.assign((std::istreambuf_iterator<char>(sourceFile)), std::istreambuf_iterator<char>());
			}
			if (source.empty())
				return result;
			ShaderIncludeHandler includes(std::filesystem::path(a_path).parent_path());
			winrt::com_ptr<ID3DBlob> preprocessed;
			winrt::com_ptr<ID3DBlob> errors;
			if (FAILED(D3DPreprocess(source.data(), source.size(), a_pathString.c_str(), a_defines, &includes, preprocessed.put(), errors.put())) || !preprocessed)
				return result;
			result.source.assign(static_cast<const char*>(preprocessed->GetBufferPointer()), preprocessed->GetBufferSize());
			if (!result.source.empty() && result.source.back() == '\0')
				result.source.pop_back();
			if (result.source.empty())
				return result;
			// Developer Mode keeps #line in the key: stripping it would share debug info with another variant's source lines.
			const auto keyText = globals::state->IsDeveloperMode() ? result.source : Util::CompileDedupe::StripLineDirectives(result.source);
			const auto key = Util::CompileDedupe::MakeKey({ keyText, "main", GetShaderProfile(a_class), a_flags });
			result.preprocessNs = ElapsedNs(preprocessStart);
			if (key == Util::ContentHash::Hash128{})
				return result;  // hashing failed: compile from the snapshot, but share and store nothing
			result.key = key;
			const auto waitStart = std::chrono::steady_clock::now();
			auto acquired = GetCompileDedupe().Acquire(key);
			result.waitNs = ElapsedNs(waitStart);
			result.compileFailed = acquired.compileFailed;
			if (acquired.compileFailed)
				return result;
			if (!acquired.blob) {
				// This task owns the compile; a stored blob from an earlier session saves it, and reaches identical tasks waiting on the ticket.
				if (const auto* store = GetContentStore()) {
					const auto storeStart = std::chrono::steady_clock::now();
					auto stored = ReadStoredBlob(*store, key);
					result.storeNs = ElapsedNs(storeStart);
					if (stored) {
						acquired.ticket->Publish(stored->GetBufferPointer(), stored->GetBufferSize());
						result.blob = stored.detach();
						result.fromStore = true;
						return result;
					}
				}
				result.ticket.emplace(std::move(*acquired.ticket));
				return result;
			}
			if (SUCCEEDED(D3DCreateBlob(acquired.blob->size(), &result.blob)))
				std::memcpy(result.blob->GetBufferPointer(), acquired.blob->data(), acquired.blob->size());
			return result;
		}

		static ID3DBlob* CompileShader(ShaderClass shaderClass, const RE::BSShader& shader, uint32_t descriptor, bool useDiskCache)
		{
			if (!SShaderCache::ResolveImageSpaceDescriptor(shader, descriptor)) {
				return nullptr;
			}

			// check hashmap
			auto& cache = ShaderCache::Instance();
			ID3DBlob* shaderBlob = cache.GetCompletedShader(shaderClass, shader, descriptor);

			if (shaderBlob) {
				// already compiled before
				logger::debug("Shader already compiled; using cache: {}", SShaderCache::GetShaderString(shaderClass, shader, descriptor));
				cache.IncCacheHitTasks();
				return shaderBlob;
			}
			const auto type = shader.shaderType.get();
			auto& stats = cache.GetTypeStats(type);
			stats.tasks++;

			// prepare preprocessor defines (before the disk lookup: the disk-cache file name hashes them)
			std::array<D3D_SHADER_MACRO, 64> defines{};
			BuildCompileDefines(shaderClass, shader, descriptor, defines);
			// (44j, upstream) Release disk-cache compiles skip fxc's validation pass on its own output; bytecode is unchanged.
			const uint32_t flags = GetCompileFlags(useDiskCache, shaderClass, type);

			// check diskcache
			const auto diskStart = std::chrono::steady_clock::now();
			const std::wstring diskPath = useDiskCache ? GetDiskPathForInputs(shader.fxpFilename, descriptor, shaderClass, defines.data(), flags) : std::wstring{};

			if (!diskPath.empty() && std::filesystem::exists(diskPath)) {
				// check build time of cache
				auto diskCacheTime = cache.UseFileWatcher() ? std::chrono::clock_cast<std::chrono::system_clock>(std::filesystem::last_write_time(diskPath)) : system_clock::now();
				if (cache.ShaderModifiedSince(shader.fxpFilename, diskCacheTime)) {
					logger::debug("Diskcached shader {} older than {}", SIE::SShaderCache::GetShaderString(shaderClass, shader, descriptor, true), std::format("{:%Y%m%d%H%M}", diskCacheTime));
				} else if (auto intactBlob = ReadIntactBlob(diskPath); !intactBlob) {
					logger::error("Failed to load {} shader {}::{:X}", magic_enum::enum_name(shaderClass), magic_enum::enum_name(type), descriptor);
				} else {
					shaderBlob = intactBlob.detach();
					logger::debug("Loaded shader from {}", Util::WStringToString(diskPath));
					cache.IncDiskHitTasks();
					stats.diskHits++;
					stats.diskNs += ElapsedNs(diskStart);
					cache.AddCompletedShader(shaderClass, shader, descriptor, shaderBlob, diskPath);
					return shaderBlob;
				}
			}
			stats.diskNs += ElapsedNs(diskStart);

			const std::wstring path = GetShaderPath(
				shader.shaderType == RE::BSShader::Type::ImageSpace ?
					static_cast<const RE::BSImagespaceShader&>(shader).originalShaderName :
					shader.fxpFilename);
			auto pathString = Util::WStringToString(path);
			if (!std::filesystem::exists(path)) {
				logger::error("Failed to compile {} shader {}::{:X}: {} does not exist", magic_enum::enum_name(shaderClass), magic_enum::enum_name(type), descriptor, pathString);
				return nullptr;
			}
			logger::debug("Compiling {} {}:{}:{:X} to {}", pathString, magic_enum::enum_name(type), magic_enum::enum_name(shaderClass), descriptor, MergeDefinesString(defines));

			// compile shaders
			ID3DBlob* errorBlob = nullptr;

			// (44j) Preprocess once with the real defines: identical code shares one compile (#2836) and a blob
			// stored by an earlier session is restored instead of compiled (#2840).
			auto shared = AcquireSharedCompile(shaderClass, path, pathString, defines.data(), flags);
			stats.preprocessNs += shared.preprocessNs;
			stats.waitNs += shared.waitNs;
			stats.storeNs += shared.storeNs;
			shaderBlob = shared.blob;
			auto& dedupeTicket = shared.ticket;
			const bool dedupeHit = shaderBlob != nullptr;
			if (shared.fromStore) {
				cache.IncContentStoreHitTasks();
				stats.storeHits++;
			} else if (dedupeHit) {
				cache.IncContentDedupeTasks();
				stats.shared++;
			}

			// Compiling the preprocessed snapshot keeps the published bytecode matched to the key if the files change meanwhile.
			const bool fromSnapshot = !shared.source.empty();
			if (!dedupeHit && !shared.compileFailed) {
				cache.IncCompiledTasks();
				stats.compiled++;
			}
			const auto compileStart = std::chrono::steady_clock::now();
			const auto compileWith = [&](uint32_t a_flags) {
				return fromSnapshot ? D3DCompile(shared.source.data(), shared.source.size(), pathString.c_str(), nullptr, nullptr, "main",
										  GetShaderProfile(shaderClass), a_flags, 0, &shaderBlob, &errorBlob) :
				                      D3DCompileFromFile(path.c_str(), defines.data(), D3D_COMPILE_STANDARD_FILE_INCLUDE, "main",
										  GetShaderProfile(shaderClass), a_flags, 0, &shaderBlob, &errorBlob);
			};
			HRESULT compileResult = shared.compileFailed ? E_FAIL :
			                        dedupeHit            ? S_OK :
			                                               compileWith(flags);
			// (52c) A shader that fails without fxc's optimization (#3196 rule) is compiled once more with /O3, so the rule never
			// leaves a permutation uncompiled. The result is kept under the same keys (disk file, dedupe, store): it is what
			// these inputs produce under the rule, so the next start loads it instead of failing again.
			if ((FAILED(compileResult) || !shaderBlob) && !dedupeHit && !shared.compileFailed && (flags & D3DCOMPILE_SKIP_OPTIMIZATION) != 0) {
				std::string firstError = "no error text";
				if (errorBlob) {
					const std::string_view text(static_cast<const char*>(errorBlob->GetBufferPointer()), errorBlob->GetBufferSize());
					auto line = text.substr(0, text.find('\n'));
					for (size_t pos = 0; pos < text.size();) {
						const auto end = std::min(text.find('\n', pos), text.size());
						if (text.substr(pos, end - pos).find("error") != std::string_view::npos) {
							line = text.substr(pos, end - pos);
							break;
						}
						pos = end + 1;
					}
					firstError.assign(line.data(), line.size());
					while (!firstError.empty() && (firstError.back() == '\r' || firstError.back() == '\0'))
						firstError.pop_back();
					errorBlob->Release();
					errorBlob = nullptr;
				}
				if (shaderBlob) {
					shaderBlob->Release();
					shaderBlob = nullptr;
				}
				compileResult = compileWith((flags & ~D3DCOMPILE_SKIP_OPTIMIZATION) | D3DCOMPILE_OPTIMIZATION_LEVEL3);
				logger::warn("{} shader {}::{:X} failed to compile without optimization, {} with /O3: {}", magic_enum::enum_name(shaderClass),
					magic_enum::enum_name(type), descriptor, SUCCEEDED(compileResult) && shaderBlob ? "compiled" : "also failed", firstError);
			}
			if (!dedupeHit)
				stats.compileNs += ElapsedNs(compileStart);

			if (FAILED(compileResult) || !shaderBlob) {
				if (dedupeTicket)
					dedupeTicket->FailCompile();
				if (errorBlob != nullptr) {
					logger::error("Failed to compile {} shader {}::{:X}:\n{}",
						magic_enum::enum_name(shaderClass), magic_enum::enum_name(type), descriptor,
						static_cast<char*>(errorBlob->GetBufferPointer()));
					errorBlob->Release();
				} else {
					logger::error("Failed to compile {} shader {}::{:X}",
						magic_enum::enum_name(shaderClass), magic_enum::enum_name(type), descriptor);
				}
				if (shaderBlob != nullptr) {
					shaderBlob->Release();
				}

				cache.AddCompletedShader(shaderClass, shader, descriptor, nullptr);
				return nullptr;
			}
			if (errorBlob) {
				logger::debug("Shader logs:\n{}", static_cast<char*>(errorBlob->GetBufferPointer()));
				errorBlob->Release();
			}
			logger::debug("{} shader {}:{}:{:X}", shared.fromStore ? "Restored" : (dedupeHit ? "Shared" : "Compiled"),
				magic_enum::enum_name(type), magic_enum::enum_name(shaderClass), descriptor);

			// strip debug info (a shared or stored blob was stripped when it was first compiled)
			if (!globals::state->IsDeveloperMode() && !dedupeHit) {
				const auto stripStart = std::chrono::steady_clock::now();
				ID3DBlob* strippedShaderBlob = nullptr;

				const uint32_t stripFlags = D3DCOMPILER_STRIP_DEBUG_INFO |
				                            D3DCOMPILER_STRIP_TEST_BLOBS |
				                            D3DCOMPILER_STRIP_PRIVATE_DATA;

				if (SUCCEEDED(D3DStripShader(shaderBlob->GetBufferPointer(), shaderBlob->GetBufferSize(), stripFlags, &strippedShaderBlob)) && strippedShaderBlob) {
					std::swap(shaderBlob, strippedShaderBlob);
					strippedShaderBlob->Release();
				}
				stats.compileNs += ElapsedNs(stripStart);
			}

			if (dedupeTicket)
				dedupeTicket->Publish(shaderBlob->GetBufferPointer(), shaderBlob->GetBufferSize());

			// Only a blob compiled from the keyed snapshot matches its key; a reused blob is already stored or shared.
			if (!dedupeHit && fromSnapshot && shared.key) {
				if (const auto* store = GetContentStore()) {
					const auto storeStart = std::chrono::steady_clock::now();
					store->Put(StoreKey(*shared.key), shaderBlob->GetBufferPointer(), shaderBlob->GetBufferSize());
					stats.storeNs += ElapsedNs(storeStart);
				}
			}

			// save shader to disk
			bool savedToDisk = false;
			if (!diskPath.empty()) {
				const auto writeStart = std::chrono::steady_clock::now();
				auto directoryPath = std::format("Data/ShaderCache/{}", shader.fxpFilename);
				if (!std::filesystem::is_directory(directoryPath)) {
					try {
						std::filesystem::create_directories(directoryPath);
					} catch (std::filesystem::filesystem_error const& ex) {
						logger::error("Failed to create folder: {}", ex.what());
					}
				}

				// (46j) The type folder's stamp must name this source (with its startup fingerprint) before the blob
				// lands, or the next launch could keep the folder after this source changed.
				if (!SourceStamps::EnsureStamp(shader.fxpFilename, std::filesystem::path(path))) {
					logger::debug("Not saving {}: the source record for {} could not be written", Util::WStringToString(diskPath), pathString);
				} else if (!WriteBlobAtomic(diskPath, shaderBlob)) {
					logger::error("Failed to save shader to {}", Util::WStringToString(diskPath));
				} else {
					savedToDisk = true;
					logger::debug("Saved shader to {}", Util::WStringToString(diskPath));
				}
				stats.diskNs += ElapsedNs(writeStart);
			}
			cache.AddCompletedShader(shaderClass, shader, descriptor, shaderBlob, savedToDisk ? diskPath : std::wstring{});
			return shaderBlob;
		}

		std::unique_ptr<RE::BSGraphics::VertexShader> CreateVertexShader(ID3DBlob& shaderData,
			const RE::BSShader& shader, uint32_t descriptor)
		{
			static const auto perTechniqueBuffersArray =
				REL::Relocation<ID3D11Buffer**>(RELOCATION_ID(524755, 411371));
			static const auto perMaterialBuffersArray =
				REL::Relocation<ID3D11Buffer**>(RELOCATION_ID(524757, 411373));
			static const auto perGeometryBuffersArray =
				REL::Relocation<ID3D11Buffer**>(RELOCATION_ID(524759, 411375));
			static const auto bufferData = REL::Relocation<void*>(RELOCATION_ID(524965, 411446));

			auto rawPtr =
				new uint8_t[sizeof(RE::BSGraphics::VertexShader) + shaderData.GetBufferSize()];
			auto shaderPtr = new (rawPtr) RE::BSGraphics::VertexShader;
			memcpy(rawPtr + sizeof(RE::BSGraphics::VertexShader), shaderData.GetBufferPointer(),
				shaderData.GetBufferSize());
			std::unique_ptr<RE::BSGraphics::VertexShader> newShader{ shaderPtr };
			newShader->byteCodeSize = (uint32_t)shaderData.GetBufferSize();
			newShader->id = descriptor;
			newShader->shaderDesc = 0;

			winrt::com_ptr<ID3D11ShaderReflection> reflector;
			const auto reflectionResult = D3DReflect(shaderData.GetBufferPointer(), shaderData.GetBufferSize(),
				IID_PPV_ARGS(&reflector));
			if (FAILED(reflectionResult)) {
				logger::error("Failed to reflect vertex shader {}::{:X}", magic_enum::enum_name(shader.shaderType.get()),
					descriptor);
			} else {
				std::array<size_t, 3> bufferSizes = { 0, 0, 0 };
				std::fill(newShader->constantTable.begin(), newShader->constantTable.end(), static_cast<uint8_t>(0));
				ReflectConstantBuffers(*reflector.get(), bufferSizes, newShader->constantTable, newShader->shaderDesc,
					ShaderClass::Vertex, descriptor, shader);
				if (bufferSizes[0] != 0) {
					newShader->constantBuffers[0].buffer =
						(REX::W32::ID3D11Buffer*)perTechniqueBuffersArray.get()[bufferSizes[0]];
				} else {
					newShader->constantBuffers[0].buffer = nullptr;
					newShader->constantBuffers[0].data = bufferData.get();
				}
				if (bufferSizes[1] != 0) {
					newShader->constantBuffers[1].buffer =
						(REX::W32::ID3D11Buffer*)perMaterialBuffersArray.get()[bufferSizes[1]];
				} else {
					newShader->constantBuffers[1].buffer = nullptr;
					newShader->constantBuffers[1].data = bufferData.get();
				}
				if (bufferSizes[2] != 0) {
					newShader->constantBuffers[2].buffer =
						(REX::W32::ID3D11Buffer*)perGeometryBuffersArray.get()[bufferSizes[2]];
				} else {
					newShader->constantBuffers[2].buffer = nullptr;
					newShader->constantBuffers[2].data = bufferData.get();
				}
			}

			return newShader;
		}

		std::unique_ptr<RE::BSGraphics::PixelShader> CreatePixelShader(ID3DBlob& shaderData,
			const RE::BSShader& shader, uint32_t descriptor)
		{
			static const auto perTechniqueBuffersArray =
				REL::Relocation<ID3D11Buffer**>(RELOCATION_ID(524761, 411377));
			static const auto perMaterialBuffersArray =
				REL::Relocation<ID3D11Buffer**>(RELOCATION_ID(524763, 411379));
			static const auto perGeometryBuffersArray =
				REL::Relocation<ID3D11Buffer**>(RELOCATION_ID(524765, 411381));
			static const auto bufferData = REL::Relocation<void*>(RELOCATION_ID(524967, 411448));

			auto newShader = std::make_unique<RE::BSGraphics::PixelShader>();
			newShader->id = descriptor;

			winrt::com_ptr<ID3D11ShaderReflection> reflector;
			const auto reflectionResult = D3DReflect(shaderData.GetBufferPointer(),
				shaderData.GetBufferSize(), IID_PPV_ARGS(&reflector));
			if (FAILED(reflectionResult)) {
				logger::error("Failed to reflect vertex shader {}::{:X}", magic_enum::enum_name(shader.shaderType.get()),
					descriptor);
			} else {
				std::array<size_t, 3> bufferSizes = { 0, 0, 0 };
				std::ranges::fill(newShader->constantTable, (int8_t)0);
				uint64_t dummy;
				ReflectConstantBuffers(*reflector.get(), bufferSizes, newShader->constantTable,
					dummy,
					ShaderClass::Pixel, descriptor, shader);
				if (bufferSizes[0] != 0) {
					newShader->constantBuffers[0].buffer =
						(REX::W32::ID3D11Buffer*)perTechniqueBuffersArray.get()[bufferSizes[0]];
				} else {
					newShader->constantBuffers[0].buffer = nullptr;
					newShader->constantBuffers[0].data = bufferData.get();
				}
				if (bufferSizes[1] != 0) {
					newShader->constantBuffers[1].buffer =
						(REX::W32::ID3D11Buffer*)perMaterialBuffersArray.get()[bufferSizes[1]];
				} else {
					newShader->constantBuffers[1].buffer = nullptr;
					newShader->constantBuffers[1].data = bufferData.get();
				}
				if (bufferSizes[2] != 0) {
					newShader->constantBuffers[2].buffer =
						(REX::W32::ID3D11Buffer*)perGeometryBuffersArray.get()[bufferSizes[2]];
				} else {
					newShader->constantBuffers[2].buffer = nullptr;
					newShader->constantBuffers[2].data = bufferData.get();
				}
			}

			return newShader;
		}

		std::unique_ptr<RE::BSGraphics::ComputeShader> CreateComputeShader([[maybe_unused]] ID3DBlob& shaderData,
			[[maybe_unused]] const RE::BSShader& shader, uint32_t descriptor)
		{
			auto newShader = std::make_unique<RE::BSGraphics::ComputeShader>();
			newShader->id = descriptor;
			return newShader;
		}

		static bool GetImagespaceShaderDescriptor(const RE::BSImagespaceShader& imagespaceShader, uint32_t& descriptor)
		{
			using enum RE::ImageSpaceManager::ImageSpaceEffectEnum;

			static const ankerl::unordered_dense::map<std::string_view, uint32_t> descriptors{
				// { "BSImagespaceShaderISBlur", RE::ImageSpaceManager::GetCurrentIndex(ISBlur) },
				// { "BSImagespaceShaderBlur3", RE::ImageSpaceManager::GetCurrentIndex(ISBlur3) },
				// { "BSImagespaceShaderBlur5", RE::ImageSpaceManager::GetCurrentIndex(ISBlur5) },
				// { "BSImagespaceShaderBlur7", RE::ImageSpaceManager::GetCurrentIndex(ISBlur7) },
				// { "BSImagespaceShaderBlur9", RE::ImageSpaceManager::GetCurrentIndex(ISBlur9) },
				// { "BSImagespaceShaderBlur11", RE::ImageSpaceManager::GetCurrentIndex(ISBlur11) },
				// { "BSImagespaceShaderBlur13", RE::ImageSpaceManager::GetCurrentIndex(ISBlur13) },
				// { "BSImagespaceShaderBlur15", RE::ImageSpaceManager::GetCurrentIndex(ISBlur15) },
				// { "BSImagespaceShaderBrightPassBlur3", RE::ImageSpaceManager::GetCurrentIndex(ISBrightPassBlur3) },
				// { "BSImagespaceShaderBrightPassBlur5", RE::ImageSpaceManager::GetCurrentIndex(ISBrightPassBlur5) },
				// { "BSImagespaceShaderBrightPassBlur7", RE::ImageSpaceManager::GetCurrentIndex(ISBrightPassBlur7) },
				// { "BSImagespaceShaderBrightPassBlur9", RE::ImageSpaceManager::GetCurrentIndex(ISBrightPassBlur9) },
				// { "BSImagespaceShaderBrightPassBlur11", RE::ImageSpaceManager::GetCurrentIndex(ISBrightPassBlur11) },
				// { "BSImagespaceShaderBrightPassBlur13", RE::ImageSpaceManager::GetCurrentIndex(ISBrightPassBlur13) },
				// { "BSImagespaceShaderBrightPassBlur15", RE::ImageSpaceManager::GetCurrentIndex(ISBrightPassBlur15) },
				// { "BSImagespaceShaderNonHDRBlur3", RE::ImageSpaceManager::GetCurrentIndex(ISNonHDRBlur3) },
				// { "BSImagespaceShaderNonHDRBlur5", RE::ImageSpaceManager::GetCurrentIndex(ISNonHDRBlur5) },
				// { "BSImagespaceShaderNonHDRBlur7", RE::ImageSpaceManager::GetCurrentIndex(ISNonHDRBlur7) },
				// { "BSImagespaceShaderNonHDRBlur9", RE::ImageSpaceManager::GetCurrentIndex(ISNonHDRBlur9) },
				// { "BSImagespaceShaderNonHDRBlur11", RE::ImageSpaceManager::GetCurrentIndex(ISNonHDRBlur11) },
				// { "BSImagespaceShaderNonHDRBlur13", RE::ImageSpaceManager::GetCurrentIndex(ISNonHDRBlur13) },
				// { "BSImagespaceShaderNonHDRBlur15", RE::ImageSpaceManager::GetCurrentIndex(ISNonHDRBlur15) },
				// { "BSImagespaceShaderISBasicCopy", RE::ImageSpaceManager::GetCurrentIndex(ISBasicCopy) },
				// { "BSImagespaceShaderISSimpleColor", RE::ImageSpaceManager::GetCurrentIndex(ISSimpleColor) },
				// { "BSImagespaceShaderApplyReflections", RE::ImageSpaceManager::GetCurrentIndex(ISApplyReflections) },
				// { "BSImagespaceShaderISExp", RE::ImageSpaceManager::GetCurrentIndex(ISExp) },
				// { "BSImagespaceShaderISDisplayDepth", RE::ImageSpaceManager::GetCurrentIndex(ISDisplayDepth) },
				// { "BSImagespaceShaderAlphaBlend", RE::ImageSpaceManager::GetCurrentIndex(ISAlphaBlend) },
				// { "BSImagespaceShaderWaterFlow", RE::ImageSpaceManager::GetCurrentIndex(ISWaterFlow) },
				{ "BSImagespaceShaderISWaterBlend", RE::ImageSpaceManager::GetCurrentIndex(ISWaterBlend) },
				// { "BSImagespaceShaderGreyScale", RE::ImageSpaceManager::GetCurrentIndex(ISCopyGrayScale) },
				// { "BSImagespaceShaderCopy", RE::ImageSpaceManager::GetCurrentIndex(ISCopy) },
				// { "BSImagespaceShaderCopyScaleBias", RE::ImageSpaceManager::GetCurrentIndex(ISCopyScaleBias) },
				// { "BSImagespaceShaderCopyCustomViewport",
				//  RE::ImageSpaceManager::GetCurrentIndex(ISCopyCustomViewport) },
				// { "BSImagespaceShaderCopyTextureMask", RE::ImageSpaceManager::GetCurrentIndex(ISCopyTextureMask) },
				// { "BSImagespaceShaderCopyDynamicFetchDisabled",
				//  RE::ImageSpaceManager::GetCurrentIndex(ISCopyDynamicFetchDisabled) },
				{ "BSImagespaceShaderISCompositeVolumetricLighting",
					RE::ImageSpaceManager::GetCurrentIndex(ISCompositeVolumetricLighting) },
				{ "BSImagespaceShaderISCompositeLensFlare",
					RE::ImageSpaceManager::GetCurrentIndex(ISCompositeLensFlare) },
				{ "BSImagespaceShaderISCompositeLensFlareVolumetricLighting",
					RE::ImageSpaceManager::GetCurrentIndex(ISCompositeLensFlareVolumetricLighting) },
				// { "BSImagespaceShaderISDebugSnow", RE::ImageSpaceManager::GetCurrentIndex(ISDebugSnow) },
				{ "BSImagespaceShaderDepthOfField", RE::ImageSpaceManager::GetCurrentIndex(ISDepthOfField) },
				{ "BSImagespaceShaderDepthOfFieldFogged",
					RE::ImageSpaceManager::GetCurrentIndex(ISDepthOfFieldFogged) },
				{ "BSImagespaceShaderDepthOfFieldMaskedFogged",
					RE::ImageSpaceManager::GetCurrentIndex(ISDepthOfFieldMaskedFogged) },
				// { "BSImagespaceShaderDistantBlur", RE::ImageSpaceManager::GetCurrentIndex(ISDistantBlur) },
				// { "BSImagespaceShaderDistantBlurFogged",
				// 	RE::ImageSpaceManager::GetCurrentIndex(ISDistantBlurFogged) },
				// { "BSImagespaceShaderDistantBlurMaskedFogged",
				// 	RE::ImageSpaceManager::GetCurrentIndex(ISDistantBlurMaskedFogged) },
				// { "BSImagespaceShaderDoubleVision", RE::ImageSpaceManager::GetCurrentIndex(ISDoubleVision) },
				{ "BSImagespaceShaderISDownsample", RE::ImageSpaceManager::GetCurrentIndex(ISDownsample) },
				{ "BSImagespaceShaderISDownsampleIgnoreBrightest",
					RE::ImageSpaceManager::GetCurrentIndex(ISDownsampleIgnoreBrightest) },
				// { "BSImagespaceShaderISUpsampleDynamicResolution",
				// 	RE::ImageSpaceManager::GetCurrentIndex(ISUpsampleDynamicResolution) },
				{ "BSImageSpaceShaderVolumetricLighting",
					RE::ImageSpaceManager::GetCurrentIndex(ISVolumetricLighting) },
				{ "BSImagespaceShaderHDRDownSample4", RE::ImageSpaceManager::GetCurrentIndex(ISHDRDownSample4) },
				{ "BSImagespaceShaderHDRDownSample4LightAdapt",
					RE::ImageSpaceManager::GetCurrentIndex(ISHDRDownSample4LightAdapt) },
				{ "BSImagespaceShaderHDRDownSample4LumClamp",
					RE::ImageSpaceManager::GetCurrentIndex(ISHDRDownSample4LumClamp) },
				{ "BSImagespaceShaderHDRDownSample4RGB2Lum",
					RE::ImageSpaceManager::GetCurrentIndex(ISHDRDownSample4RGB2Lum) },
				{ "BSImagespaceShaderHDRDownSample16", RE::ImageSpaceManager::GetCurrentIndex(ISHDRDownSample16) },
				{ "BSImagespaceShaderHDRDownSample16LightAdapt",
					RE::ImageSpaceManager::GetCurrentIndex(ISHDRDownSample16LightAdapt) },
				{ "BSImagespaceShaderHDRDownSample16Lum",
					RE::ImageSpaceManager::GetCurrentIndex(ISHDRDownSample16Lum) },
				{ "BSImagespaceShaderHDRDownSample16LumClamp",
					RE::ImageSpaceManager::GetCurrentIndex(ISHDRDownSample16LumClamp) },
				{ "BSImagespaceShaderHDRTonemapBlendCinematic",
					RE::ImageSpaceManager::GetCurrentIndex(ISHDRTonemapBlendCinematic) },
				{ "BSImagespaceShaderHDRTonemapBlendCinematicFade",
					RE::ImageSpaceManager::GetCurrentIndex(ISHDRTonemapBlendCinematicFade) },
				// { "BSImagespaceShaderISIBLensFlares", RE::ImageSpaceManager::GetCurrentIndex(ISIBLensFlares) },

				// Those cause issue because of typo in shader name in vanilla code but at the same time they are not used by vanilla game.
				// { "BSImagespaceShaderISLightingComposite",
				//  RE::ImageSpaceManager::GetCurrentIndex(ISLightingComposite) },
				// { "BSImagespaceShaderISLightingCompositeMenu",
				//  RE::ImageSpaceManager::GetCurrentIndex(ISLightingCompositeMenu) },
				// { "BSImagespaceShaderISLightingCompositeNoDirectionalLight",
				//  RE::ImageSpaceManager::GetCurrentIndex(ISLightingCompositeNoDirectionalLight) },

				// { "BSImagespaceShaderLocalMap", RE::ImageSpaceManager::GetCurrentIndex(ISLocalMap) },
				// { "BSISWaterBlendHeightmaps", RE::ImageSpaceManager::GetCurrentIndex(ISWaterBlendHeightmaps) },
				// { "BSISWaterDisplacementClearSimulation",
				// 	RE::ImageSpaceManager::GetCurrentIndex(ISWaterDisplacementClearSimulation) },
				// { "BSISWaterDisplacementNormals",
				// 	RE::ImageSpaceManager::GetCurrentIndex(ISWaterDisplacementNormals) },
				// { "BSISWaterDisplacementRainRipple",
				// 	RE::ImageSpaceManager::GetCurrentIndex(ISWaterDisplacementRainRipple) },
				// { "BSISWaterDisplacementTexOffset",
				// 	RE::ImageSpaceManager::GetCurrentIndex(ISWaterDisplacementTexOffset) },
				// { "BSISWaterWadingHeightmap", RE::ImageSpaceManager::GetCurrentIndex(ISWaterWadingHeightmap) },
				// { "BSISWaterRainHeightmap", RE::ImageSpaceManager::GetCurrentIndex(ISWaterRainHeightmap) },
				// { "BSISWaterSmoothHeightmap", RE::ImageSpaceManager::GetCurrentIndex(ISWaterSmoothHeightmap) },
				// { "BSISWaterWadingHeightmap", RE::ImageSpaceManager::GetCurrentIndex(ISWaterWadingHeightmap) },
				// { "BSImagespaceShaderMap", RE::ImageSpaceManager::GetCurrentIndex(ISMap) },
				// { "BSImagespaceShaderMap", RE::ImageSpaceManager::GetCurrentIndex(ISMap) },
				// { "BSImagespaceShaderWorldMap", RE::ImageSpaceManager::GetCurrentIndex(ISWorldMap) },
				// { "BSImagespaceShaderWorldMapNoSkyBlur",
				// 	RE::ImageSpaceManager::GetCurrentIndex(ISWorldMapNoSkyBlur) },
				// { "BSImagespaceShaderISMinify", RE::ImageSpaceManager::GetCurrentIndex(ISMinify) },
				// { "BSImagespaceShaderISMinifyContrast", RE::ImageSpaceManager::GetCurrentIndex(ISMinifyContrast) },
				// { "BSImagespaceShaderNoiseNormalmap", RE::ImageSpaceManager::GetCurrentIndex(ISNoiseNormalmap) },
				// { "BSImagespaceShaderNoiseScrollAndBlend",
				// 	RE::ImageSpaceManager::GetCurrentIndex(ISNoiseScrollAndBlend) },
				// { "BSImagespaceShaderRadialBlur",
				// 	RE::ImageSpaceManager::GetCurrentIndex(ISRadialBlur) },
				// { "BSImagespaceShaderRadialBlurHigh", RE::ImageSpaceManager::GetCurrentIndex(ISRadialBlurHigh) },
				// { "BSImagespaceShaderRadialBlurMedium", RE::ImageSpaceManager::GetCurrentIndex(ISRadialBlurMedium) },
				{ "BSImagespaceShaderRefraction", RE::ImageSpaceManager::GetCurrentIndex(ISRefraction) },
				{ "BSImagespaceShaderISSAOCompositeSAO", RE::ImageSpaceManager::GetCurrentIndex(ISSAOCompositeSAO) },
				{ "BSImagespaceShaderISSAOCompositeFog", RE::ImageSpaceManager::GetCurrentIndex(ISSAOCompositeFog) },
				{ "BSImagespaceShaderISSAOCompositeSAOFog", RE::ImageSpaceManager::GetCurrentIndex(ISSAOCompositeSAOFog) },
				// { "BSImagespaceShaderISSAOCameraZ", RE::ImageSpaceManager::GetCurrentIndex(ISSAOCameraZ) },
				// { "BSImagespaceShaderISSILComposite", RE::ImageSpaceManager::GetCurrentIndex(ISSILComposite) },
				// { "BSImagespaceShaderISSnowSSS", RE::ImageSpaceManager::GetCurrentIndex(ISSnowSSS) },
				// { "BSImagespaceShaderISSAOBlurH", RE::ImageSpaceManager::GetCurrentIndex(ISSAOBlurH) },
				// { "BSImagespaceShaderISSAOBlurV", RE::ImageSpaceManager::GetCurrentIndex(ISSAOBlurV) },
				// { "BSImagespaceShaderISUnderwaterMask", RE::ImageSpaceManager::GetCurrentIndex(ISUnderwaterMask) },
				{ "BSImagespaceShaderISApplyVolumetricLighting", RE::ImageSpaceManager::GetCurrentIndex(ISApplyVolumetricLighting) },
				{ "BSImagespaceShaderReflectionsRayTracing", RE::ImageSpaceManager::GetCurrentIndex(ISReflectionsRayTracing) },
				//{ "BSImagespaceShaderReflectionsDebugSpecMask", RE::ImageSpaceManager::GetCurrentIndex(ISReflectionsDebugSpecMask) },

				{ "BSImagespaceShaderVolumetricLightingRaymarchCS", 256 },
				{ "BSImagespaceShaderVolumetricLightingGenerateCS", 257 },
				{ "BSImagespaceShaderVolumetricLightingBlurHCS", RE::ImageSpaceManager::GetCurrentIndex(ISVolumetricLightingBlurHCS) },
				{ "BSImagespaceShaderVolumetricLightingBlurVCS", RE::ImageSpaceManager::GetCurrentIndex(ISVolumetricLightingBlurVCS) },

				// VR only shaders
				// Disable BSImagespaceShaderCopyDepthBuffer since we don't have it REed and it causes issues with cache and upscaling
				// https://github.com/doodlum/skyrim-community-shaders/issues/1552
				// { "BSImagespaceShaderCopyDepthBuffer", RE::ImageSpaceManager::GetCurrentIndex(ISCopyDepthBuffer) },
				// { "BSImagespaceShaderCopyDepthBuffer_DR", RE::ImageSpaceManager::GetCurrentIndex(ISCopyDepthBuffer_DR) },
				// { "BSImagespaceShaderCopyDepthBufferTargetSize", RE::ImageSpaceManager::GetCurrentIndex(ISCopyDepthBufferTargetSize) },
				{ "BSImagespaceShaderGraphicsTextureFilterMode", RE::ImageSpaceManager::GetCurrentIndex(ISGraphicsTextureFilterMode) },
				{ "BSImagespaceShaderISDownsampleHierarchicalDepthBufferCS", RE::ImageSpaceManager::GetCurrentIndex(ISDownsampleHierarchicalDepthBufferCS) },
				{ "BSImagespaceShaderISDiffScaleDownsampleDepthBufferCS", RE::ImageSpaceManager::GetCurrentIndex(ISDiffScaleDownsampleDepthBufferCS) },
				{ "BSImagespaceShaderISFullScreenVR", RE::ImageSpaceManager::GetCurrentIndex(ISFullScreenVR) },
				{ "BSImagespaceShaderISTransformLvl7PreTest", RE::ImageSpaceManager::GetCurrentIndex(ISTransformLvl7PreTest) },
				{ "BSImagespaceShaderISLvl6PreTest", RE::ImageSpaceManager::GetCurrentIndex(ISLvl6PreTest) },
				{ "BSImagespaceShaderISLvl5PreTest", RE::ImageSpaceManager::GetCurrentIndex(ISLvl5PreTest) },
				{ "BSImagespaceShaderISLvl4PreTest", RE::ImageSpaceManager::GetCurrentIndex(ISLvl4PreTest) },
				{ "BSImagespaceShaderISLvl3PreTest", RE::ImageSpaceManager::GetCurrentIndex(ISLvl3PreTest) },
				{ "BSImagespaceShaderISLvl2PreTest", RE::ImageSpaceManager::GetCurrentIndex(ISLvl2PreTest) },
				{ "BSImagespaceShaderISLvl1PreTest", RE::ImageSpaceManager::GetCurrentIndex(ISLvl1PreTest) },
				{ "BSImagespaceShaderISLvl0PreTest", RE::ImageSpaceManager::GetCurrentIndex(ISLvl0PreTest) },
				{ "BSImagespaceShaderISSetupPreTest", RE::ImageSpaceManager::GetCurrentIndex(ISSetupPreTest) },
			};

			auto it = descriptors.find(imagespaceShader.name);
			if (it == descriptors.cend()) {
				return false;
			}
			descriptor = it->second;
			return true;
		}

		static bool ResolveImageSpaceDescriptor(const RE::BSShader& shader, uint32_t& descriptor)
		{
			if (shader.shaderType == RE::BSShader::Type::ImageSpace) {
				const auto& isShader = static_cast<const RE::BSImagespaceShader&>(shader);
				return GetImagespaceShaderDescriptor(isShader, descriptor);
			}
			return true;
		}
	}

	RE::BSGraphics::VertexShader* ShaderCache::GetVertexShader(const RE::BSShader& shader,
		uint32_t descriptor)
	{
		if (!SShaderCache::ResolveImageSpaceDescriptor(shader, descriptor)) {
			return nullptr;
		}

		auto state = globals::state;
		if (globals::game::isVR && strcmp(shader.fxpFilename, "OBBOcclusionTesting") == 0)
			// use vanilla shader
			return nullptr;

		if (!((ShaderCache::IsSupportedShader(shader) || state->IsDeveloperMode() && state->IsShaderEnabled(shader)) && state->enableVShaders)) {
			return nullptr;
		}

		if (state->IsDeveloperMode()) {
			// Track this shader as active
			TrackActiveShader(ShaderClass::Vertex, shader, descriptor);

			auto key = SIE::SShaderCache::GetShaderString(ShaderClass::Vertex, shader, descriptor, true);
			if (blockedKeyIndex != -1 && !blockedKey.empty() && key == blockedKey) {
				if (std::find(blockedIDs.begin(), blockedIDs.end(), descriptor) == blockedIDs.end()) {
					blockedIDs.push_back(descriptor);
					logger::debug("Skipping blocked shader {:X}:{} total: {}", descriptor, blockedKey, blockedIDs.size());
				}
				return nullptr;
			}
		}

		// (46l) World-render split: the lookup's lock wait and the miss hand-off (measurement only).
		const bool worldTimed = Util::WorldTiming::On();
		const uint64_t lookupStart = worldTimed ? Util::WorldTiming::Stamp() : 0;
		{
			std::lock_guard lockGuard(vertexShadersMutex);
			if (worldTimed)
				Util::WorldTiming::AddLookup(lookupStart);
			auto& typeCache = vertexShaders[static_cast<size_t>(shader.shaderType.underlying())];
			auto it = typeCache.find(descriptor);
			if (it != typeCache.end()) {
				return it->second.get();
			}
		}

		// (54o) A miss is always queued (Enable Async is gone: no frame waits for an engine shader); the game draws with its own shader until it
		// is ready.
		Util::FrameTrace::OnShaderMiss(true);
		const uint64_t missStart = worldTimed ? Util::WorldTiming::Stamp() : 0;
		compilationSet.Add({ ShaderClass::Vertex, shader, descriptor });
		if (worldTimed)
			Util::WorldTiming::AddMiss(missStart);
		return nullptr;
	}

	RE::BSGraphics::PixelShader* ShaderCache::GetPixelShader(const RE::BSShader& shader,
		uint32_t descriptor)
	{
		auto state = globals::state;
		if (globals::game::isVR && strcmp(shader.fxpFilename, "OBBOcclusionTesting") == 0)
			// use vanilla shader
			return nullptr;

		if (!((ShaderCache::IsSupportedShader(shader) || state->IsDeveloperMode() && state->IsShaderEnabled(shader)) && state->enablePShaders)) {
			return nullptr;
		}

		if (!SShaderCache::ResolveImageSpaceDescriptor(shader, descriptor)) {
			return nullptr;
		}

		if (state->IsDeveloperMode()) {
			// Track this shader as active
			TrackActiveShader(ShaderClass::Pixel, shader, descriptor);

			auto key = SIE::SShaderCache::GetShaderString(ShaderClass::Pixel, shader, descriptor, true);
			if (blockedKeyIndex != -1 && !blockedKey.empty() && key == blockedKey) {
				if (std::find(blockedIDs.begin(), blockedIDs.end(), descriptor) == blockedIDs.end()) {
					blockedIDs.push_back(descriptor);
					logger::debug("Skipping blocked shader {:X}:{} total: {}", descriptor, blockedKey, blockedIDs.size());
				}
				return nullptr;
			}
		}

		// (46l) World-render split: the lookup's lock wait and the miss hand-off (measurement only).
		const bool worldTimed = Util::WorldTiming::On();
		const uint64_t lookupStart = worldTimed ? Util::WorldTiming::Stamp() : 0;
		{
			std::lock_guard lockGuard(pixelShadersMutex);
			if (worldTimed)
				Util::WorldTiming::AddLookup(lookupStart);
			auto& typeCache = pixelShaders[static_cast<size_t>(shader.shaderType.underlying())];
			auto it = typeCache.find(descriptor);
			if (it != typeCache.end()) {
				return it->second.get();
			}
		}

		// (54o) A miss is always queued (Enable Async is gone: no frame waits for an engine shader); the game draws with its own shader until it
		// is ready.
		Util::FrameTrace::OnShaderMiss(true);
		const uint64_t missStart = worldTimed ? Util::WorldTiming::Stamp() : 0;
		compilationSet.Add({ ShaderClass::Pixel, shader, descriptor });
		if (worldTimed)
			Util::WorldTiming::AddMiss(missStart);
		return nullptr;
	}

	RE::BSGraphics::ComputeShader* ShaderCache::GetComputeShader(const RE::BSShader& shader,
		uint32_t descriptor)
	{
		auto state = globals::state;
		if (!((ShaderCache::IsSupportedShader(shader) || state->IsDeveloperMode() && state->IsShaderEnabled(shader)) && state->enableCShaders)) {
			return nullptr;
		}

		if (!SShaderCache::ResolveImageSpaceDescriptor(shader, descriptor)) {
			return nullptr;
		}

		if (state->IsDeveloperMode()) {
			// Track this shader as active
			TrackActiveShader(ShaderClass::Compute, shader, descriptor);

			auto key = SIE::SShaderCache::GetShaderString(ShaderClass::Compute, shader, descriptor, true);
			if (blockedKeyIndex != -1 && !blockedKey.empty() && key == blockedKey) {
				if (std::find(blockedIDs.begin(), blockedIDs.end(), descriptor) == blockedIDs.end()) {
					blockedIDs.push_back(descriptor);
					logger::debug("Skipping blocked shader {:X}:{} total: {}", descriptor, blockedKey, blockedIDs.size());
				}
				return nullptr;
			}
		}

		{
			std::lock_guard lockGuard(computeShadersMutex);
			auto& typeCache = computeShaders[static_cast<size_t>(shader.shaderType.underlying())];
			auto it = typeCache.find(descriptor);
			if (it != typeCache.end()) {
				return it->second.get();
			}
		}

		// (54o) A miss is always queued (Enable Async is gone): the engine's own shader until it is ready.
		Util::FrameTrace::OnShaderMiss(true);
		compilationSet.Add({ ShaderClass::Compute, shader, descriptor });
		return nullptr;
	}

	ShaderCache::~ShaderCache()
	{
		Clear();
		StopFileWatcher();
		// (44j) The management loop lives on managementJthread. Ask it to stop and give it a moment, but never
		// join: this runs from static destruction at process exit, where a join can hang on the loader lock.
		ssource.request_stop();
		if (managementJthread.joinable()) {
			WaitForSingleObject(static_cast<HANDLE>(managementJthread.native_handle()), 1000);
			managementJthread.detach();
		}
		if (!compilationPool.wait_for_tasks_duration(std::chrono::milliseconds(1000))) {
			logger::info("Compile tasks still running at shutdown");
		}
	}

	void ShaderCache::Clear()
	{
		{
			std::lock_guard lockGuardV(vertexShadersMutex);
			for (auto& shaders : vertexShaders) {
				for (auto& [id, shader] : shaders) {
					shader->shader->Release();
				}
				shaders.clear();
			}
		}
		{
			std::lock_guard lockGuardP(pixelShadersMutex);
			for (auto& shaders : pixelShaders) {
				for (auto& [id, shader] : shaders) {
					shader->shader->Release();
				}
				shaders.clear();
			}
		}
		{
			std::lock_guard lockGuardC(computeShadersMutex);
			for (auto& shaders : computeShaders) {
				for (auto& [id, shader] : shaders) {
					shader->shader->Release();
				}
				shaders.clear();
			}
		}
		{
			std::unique_lock lockM{ mapMutex };
			shaderMap.clear();
		}
		{
			std::unique_lock lockH{ hlslMapMutex };
			hlslToShaderMap.clear();
		}
		compilationSet.Clear();
		globals::deferred->ClearShaderCache();
		for (auto* feature : Feature::GetFeatureList()) {
			if (feature->loaded) {
				feature->ClearShaderCache();
			}
		}
	}

	template <typename ShaderType, typename MutexType>
	void ReleaseShader(ShaderType& shaders,
		MutexType& mutex, RE::BSShader::Type type, uint32_t descriptor)
	{
		std::lock_guard<MutexType> lockGuard(mutex);

		if (static_cast<size_t>(type) < shaders.size()) {
			auto& shaderMap = shaders[static_cast<size_t>(type)];
			auto shaderIt = shaderMap.find(descriptor);
			if (shaderIt != shaderMap.end()) {
				auto& shaderPtr = shaderIt->second;
				if (shaderPtr && shaderPtr->shader) {
					shaderPtr->shader->Release();
				}
				shaderMap.erase(shaderIt);
			}
		}
	}
	bool ShaderCache::Clear(const std::string& a_path)
	{
		std::string lowerFilePath = Util::FixFilePath(a_path);

		// Step 1: Lock hlslMapMutex to find and copy the relevant entries
		std::set<hlslRecord> entries;
		{
			std::unique_lock lockH{ hlslMapMutex };
			auto it = hlslToShaderMap.find(lowerFilePath);

			if (it == hlslToShaderMap.end()) {
				return false;
			}

			entries = it->second;  // Copy the entries
			hlslToShaderMap.erase(it);
		}

		// Step 2: Process the copied entries without holding hlslMapMutex
		for (auto& entry : entries) {
			// Remove shader key from shaderMap
			{
				std::unique_lock lockM{ mapMutex };
				shaderMap.erase(entry.key);
			}

			// Handle vertex, pixel, and compute shaders (each will lock)
			switch (entry.shaderClass) {
			case SIE::ShaderClass::Vertex:
				ReleaseShader(vertexShaders, vertexShadersMutex, entry.type, entry.descriptor);
				break;
			case SIE::ShaderClass::Pixel:
				ReleaseShader(pixelShaders, pixelShadersMutex, entry.type, entry.descriptor);
				break;
			case SIE::ShaderClass::Compute:
				ReleaseShader(computeShaders, computeShadersMutex, entry.type, entry.descriptor);
				break;
			default:
				logger::warn("Unexpected shader class: {}", static_cast<int>(entry.shaderClass));
				break;
			}

			// Delete the associated file
			const auto& filePath = entry.diskPath;
			const auto& filePathString = Util::WStringToString(filePath);
			if (!filePath.empty()) {  // (46j) empty when the shader was never written to the disk cache
				std::scoped_lock lockD{ compilationSet.compilationMutex };
				std::error_code ec;  // Use the error_code overload to avoid exceptions for non-critical errors like the file not existing.
				if (const bool removed = std::filesystem::remove(filePath, ec); ec) {
					logger::warn("Error while trying to delete {}: {}", filePathString, ec.message());
				} else if (removed) {
					logger::debug("Deleted {}", filePathString);
				}  // If !removed and no error, the file didn't exist, which is fine.
			}

			logger::debug("Marking recompile for shader: {}", entry.key);
		}

		if (!entries.empty()) {
			logger::debug("Marked {} entries for recompile due to change to {}", entries.size(), a_path);
			compilationSet.Clear();
		}

		return true;
	}

	void ShaderCache::Clear(RE::BSShader::Type a_type)
	{
		logger::debug("Clearing cache for {}", magic_enum::enum_name(a_type));
		std::lock_guard lockGuardV(vertexShadersMutex);
		{
			for (auto& [id, shader] : vertexShaders[static_cast<size_t>(a_type)]) {
				shader->shader->Release();
			}
			vertexShaders[static_cast<size_t>(a_type)].clear();
		}
		std::lock_guard lockGuardP(pixelShadersMutex);
		{
			for (auto& [id, shader] : pixelShaders[static_cast<size_t>(a_type)]) {
				shader->shader->Release();
			}
			pixelShaders[static_cast<size_t>(a_type)].clear();
		}
		std::lock_guard lockGuardC(computeShadersMutex);
		{
			for (auto& [id, shader] : computeShaders[static_cast<size_t>(a_type)]) {
				shader->shader->Release();
			}
			computeShaders[static_cast<size_t>(a_type)].clear();
		}
		ClearShaderMap(a_type);
		compilationSet.Clear();
	}

	bool ShaderCache::AddCompletedShader(ShaderClass shaderClass, const RE::BSShader& shader, uint32_t descriptor, ID3DBlob* a_blob, const std::wstring& a_diskPath)
	{
		Util::FrameTrace::NoteJob(Util::FrameTrace::Job::ShaderCompiled);  // (47p)
		auto key = SIE::SShaderCache::GetShaderString(shaderClass, shader, descriptor, true);
		auto keyWithDescriptor = SIE::SShaderCache::GetShaderString(shaderClass, shader, descriptor, false);
		auto status = a_blob ? ShaderCompilationTask::Status::Completed : ShaderCompilationTask::Status::Failed;
		logger::debug("Adding {} shader to map: {}", magic_enum ::enum_name(status), keyWithDescriptor);
		{
			std::unique_lock lockM{ mapMutex };
			shaderMap.insert_or_assign(key, ShaderCacheResult{ a_blob, status, system_clock::now() });
		}
		const std::wstring path = SIE::SShaderCache::GetShaderPath(
			shader.shaderType == RE::BSShader::Type::ImageSpace ?
				static_cast<const RE::BSImagespaceShader&>(shader).originalShaderName :
				shader.fxpFilename);
		auto pathString = Util::WStringToString(path);
		if (a_blob) {  // only create hlsl record if successful
			std::string lowerFilePath = Util::FixFilePath(pathString);
			{
				std::unique_lock lockH{ hlslMapMutex };
				auto it = hlslToShaderMap.find(lowerFilePath);
				hlslRecord newRecord{ key, shader.shaderType.get(), descriptor, shaderClass, a_diskPath };

				if (it != hlslToShaderMap.end()) {
					auto& entries = it->second;

					// Find and remove existing record with the same key
					auto existingRecord = std::find_if(entries.begin(), entries.end(),
						[&](const hlslRecord& r) { return r.key == key; });

					if (existingRecord != entries.end()) {
						entries.erase(existingRecord);  // Remove the old record
					}

					// Insert the new or updated record
					entries.insert(newRecord);
				} else {
					// Create a new entry in hlslToShaderMap for this file path
					hlslToShaderMap.emplace(lowerFilePath, std::set<hlslRecord>{ newRecord });
				}
			}
		}

		return a_blob != nullptr;
	}

	ID3DBlob* ShaderCache::GetCompletedShader(const std::string& a_key)
	{
		std::string type = SIE::SShaderCache::GetTypeFromShaderString(a_key);
		UpdateShaderModifiedTime(type);
		std::scoped_lock lockM{ mapMutex };
		if (!shaderMap.empty() && shaderMap.contains(a_key)) {
			if (ShaderModifiedSince(type, shaderMap.at(a_key).compileTime)) {
				logger::debug("Shader {} compiled {} before changes at {}",
					a_key,
					std::format("{:%H:%M:%S}", shaderMap.at(a_key).compileTime),
					std::format("{:%H:%M:%S}", GetModifiedShaderMapTime(type)));
				return nullptr;
			}
			auto status = shaderMap.at(a_key).status;
			if (status != ShaderCompilationTask::Status::Pending)
				return shaderMap.at(a_key).blob;
		}
		return nullptr;
	}

	ID3DBlob* ShaderCache::GetCompletedShader(ShaderClass shaderClass, const RE::BSShader& shader,
		uint32_t descriptor)
	{
		auto key = SIE::SShaderCache::GetShaderString(shaderClass, shader, descriptor, true);
		return GetCompletedShader(key);
	}

	ID3DBlob* ShaderCache::GetCompletedShader(const ShaderCompilationTask& a_task)
	{
		auto key = a_task.GetString();
		return GetCompletedShader(key);
	}

	ShaderCompilationTask::Status ShaderCache::GetShaderStatus(const std::string& a_key)
	{
		std::scoped_lock lockM{ mapMutex };
		if (!shaderMap.empty() && shaderMap.contains(a_key)) {
			return shaderMap.at(a_key).status;
		}
		return ShaderCompilationTask::Status::Pending;
	}

	std::string ShaderCache::GetShaderStatsString(bool a_timeOnly, bool a_elapsedOnly)
	{
		return compilationSet.GetStatsString(a_timeOnly, a_elapsedOnly);
	}

	inline bool ShaderCache::IsShaderSourceAvailable(const RE::BSShader& shader)
	{
		const std::wstring path = SIE::SShaderCache::GetShaderPath(shader.fxpFilename);

		std::string strPath;
		std::transform(path.begin(), path.end(), std::back_inserter(strPath), [](wchar_t c) {
			return (char)c;
		});
		try {
			return std::filesystem::exists(path);
		} catch (const std::filesystem::filesystem_error& e) {
			logger::warn("Error accessing {} : {}", strPath, e.what());
			return false;
		}
	}

	bool ShaderCache::IsCompiling()
	{
		// (54o) Every kind of task: the engine shaders by the counts as before, the other kinds also by their own outstanding count (a Clear
		// resets the counts but never drops them).
		return (compilationSet.totalTasks && compilationSet.completedTasks + compilationSet.failedTasks < compilationSet.totalTasks) ||
		       compilationSet.workOutstanding.load() != 0;
	}

	namespace
	{
		thread_local bool t_compileThread = false;  // (54o) one of the pool's compile threads
	}

	bool ShaderCache::OnCompileThread() { return t_compileThread; }

	void ShaderCache::SubmitWork(ShaderCompilationTask::Kind a_kind, std::string a_name, double a_costMs, std::function<bool()> a_run)
	{
		auto work = std::make_shared<ShaderCompilationTask::Work>();
		work->run = std::move(a_run);
		work->name = std::move(a_name);
		work->costMs = a_costMs;
		compilationSet.AddWork(ShaderCompilationTask(a_kind, std::move(work)));
	}

	bool ShaderCache::RunWork(ShaderCompilationTask::Kind a_kind, std::string a_name, std::function<bool()> a_run)
	{
		if (t_compileThread) {
			// A compile thread waiting for a queued task could hold the last free slot: it runs here (and is counted as one task).
			bool ok = false;
			try {
				ok = a_run && a_run();
			} catch (...) {
				ok = false;
			}
			compilationSet.CountInline(a_kind, ok);
			return ok;
		}
		auto work = std::make_shared<ShaderCompilationTask::Work>();
		work->run = std::move(a_run);
		work->name = std::move(a_name);
		work->urgent = true;
		compilationSet.AddWork(ShaderCompilationTask(a_kind, work));
		std::unique_lock lock(work->mutex);
		work->cv.wait(lock, [&]() { return work->done; });
		return work->ok;
	}

	double ShaderCache::WaitForCompilation(const char* a_what)
	{
		if (backgroundCompilation || !IsCompiling())
			return 0.0;
		const auto t0 = std::chrono::steady_clock::now();
		logger::info("[Precompile] {}: waiting for the shader compilation ({} of {} tasks done; the skip key goes on without it)", a_what,
			GetCompletedTasks() + GetFailedTasks(), GetTotalTasks());
		const auto key = static_cast<int>(Menu::GetSingleton()->GetSettings().SkipCompilationKey);
		bool keyWasDown = key != 0 && (GetAsyncKeyState(key) & 0x8000) != 0;
		while (IsCompiling() && !backgroundCompilation) {
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
			if (key != 0) {
				const bool down = (GetAsyncKeyState(key) & 0x8000) != 0;
				DWORD pid = 0;
				if (HWND window = GetForegroundWindow())
					GetWindowThreadProcessId(window, &pid);
				if (down && !keyWasDown && pid == GetCurrentProcessId()) {
					backgroundCompilation = true;  // the skip key, as the menu's handler does it
					logger::info("[Precompile] {}: the skip key: the rest compiles in the background", a_what);
				}
				keyWasDown = down;
			}
		}
		const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
		logger::info("[Precompile] {}: waited {:.0f} ms ({})", a_what, ms, IsCompiling() ? "skipped; the rest compiles in the background" : "all compiled");
		return ms;
	}

	bool ShaderCache::IsEnabled() const
	{
		return isEnabled;
	}

	void ShaderCache::SetEnabled(bool value)
	{
		isEnabled = value;
	}



	bool ShaderCache::IsDump() const
	{
		return isDump;
	}

	void ShaderCache::SetDump(bool value)
	{
		isDump = value;
	}

	bool ShaderCache::IsDiskCache() const
	{
		return isDiskCache;
	}

	void ShaderCache::SetDiskCache(bool value)
	{
		isDiskCache = value;
	}

	void ShaderCache::DeleteDiskCache(bool a_keepContentStore)
	{
		std::scoped_lock lock{ compilationSet.compilationMutex };
		try {
			if (!a_keepContentStore) {
				std::filesystem::remove_all(L"Data/ShaderCache");
			} else if (std::filesystem::exists(L"Data/ShaderCache")) {
				for (const auto& entry : std::filesystem::directory_iterator(L"Data/ShaderCache")) {
					if (entry.path().filename().wstring() != Util::ShaderContentStore::kDirName)
						std::filesystem::remove_all(entry.path());
				}
			}
			logger::info("Deleted disk cache{}", a_keepContentStore ? " (kept the shader content store)" : "");
		} catch (std::filesystem::filesystem_error const& ex) {
			logger::error("Failed to delete disk cache: {}", ex.what());
		}
		// (46j) The type folders and their stamps are gone; the next blob written to a folder stamps it afresh.
		SShaderCache::SourceStamps::ForgetStamps();
	}

	void SShaderCache::NoteCompileShaderRenewFailed()
	{
		SShaderCache::SourceStamps::compileShaderRenewFailures.fetch_add(1);
	}

	void ShaderCache::RecordCompleteStart()
	{
		// (V0) Only a start whose game-start compile ran to the end counts (not skipped, still compiling or quit before here), and only
		// when every CompileShader hit renewed its entry: then every entry this session used carries a time at or after its start.
		const char* reason = nullptr;
		if (!IsDiskCache())
			reason = "the disk cache is off";
		else if (backgroundCompilation)
			reason = "the game-start compile was skipped";
		else if (IsCompiling())
			reason = "the game-start compile is still running";
		else if (const auto failures = SShaderCache::SourceStamps::compileShaderRenewFailures.load(); failures != 0)
			reason = "a cache hit could not renew its entry";
		else if (SShaderCache::SourceStamps::compileShaderSessionStart.load() == 0)
			reason = "the disk cache was not validated";
		if (reason) {
			logger::info("Disk cache [CompileShader]: this start is not counted as complete ({})", reason);
			return;
		}
		const auto onRecord = Util::CompileShaderRetention::RecordCompleteStart(SShaderCache::SourceStamps::CompileShaderDir(),
			SShaderCache::SourceStamps::compileShaderSessionStart.load(), std::format(L"{}", GetCurrentProcessId()));
		if (onRecord)
			logger::info("Disk cache [CompileShader]: recorded a complete start ({} on record)", onRecord);
		else
			logger::warn("Disk cache [CompileShader]: failed to record a complete start");
	}

	void ShaderCache::ValidateDiskCache()
	{
		const auto start = std::chrono::steady_clock::now();
		// (V0) This session's start for the CompileShader retention rule: before any entry is used or the folder is checked.
		SShaderCache::SourceStamps::compileShaderSessionStart.store(Util::CompileShaderRetention::Now());
		// (46j) Fingerprint every shader source's include closure first: the per-type check below and every stamp
		// written later in this session use these startup values.
		const auto filesRead = SShaderCache::SourceStamps::SnapshotSources();
		logger::info("Shader source fingerprints: {} files read ({} ms)", filesRead,
			std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());

		CSimpleIniA ini;
		ini.SetUnicode();
		ini.LoadFile(L"Data\\ShaderCache\\Info.ini");
		bool valid = true;

		// Whole-cache checks: the cache format (SHADER_CACHE_VERSION, also bumped when C++ changes how descriptors map
		// to defines) and the set of installed features. A feature's ini Version alone no longer drops anything (46j):
		// shader content is covered by the per-type source fingerprints and every define by the blob file names.
		if (auto version = ini.GetValue("Cache", "Version")) {
			if (strcmp(SHADER_CACHE_VERSION.string().c_str(), version) != 0) {
				logger::info("Disk cache version {} differs from {}: dropping every shader type", version, SHADER_CACHE_VERSION.string());
				valid = false;
			} else if (!globals::state->ValidateCache(ini)) {
				logger::info("Installed features changed since the disk cache was built: dropping every shader type");
				valid = false;
			}
		} else {
			logger::info("Disk cache has no version record: dropping every shader type");
			valid = false;
		}

		if (valid) {
			SShaderCache::SourceStamps::ValidateTypeDirectories();
		} else {
			// Stored blobs are keyed by their own inputs, so they stay valid across plugin, feature and source changes.
			DeleteDiskCache(true);
		}
		logger::info("Disk cache validated in {} ms",
			std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());

		// (44j) Record the decision right away: before 44j Info.ini was only written after the startup compile,
		// so quitting mid-compile wiped the partial cache again on the next launch. Every blob written from here
		// on belongs to this exact configuration. kDataLoaded still rewrites it as before.
		if (IsDiskCache())
			WriteDiskCacheInfo();
	}

	void ShaderCache::WriteDiskCacheInfo()
	{
		CSimpleIniA ini;
		ini.SetUnicode();
		ini.SetValue("Cache", "Version", SHADER_CACHE_VERSION.string().c_str());
		globals::state->WriteDiskCacheInfo(ini);
		std::error_code ec;
		std::filesystem::create_directories(L"Data/ShaderCache", ec);
		if (ini.SaveFile(L"Data\\ShaderCache\\Info.ini") < 0)
			logger::warn("Failed to save disk cache info");
		else
			logger::info("Saved disk cache info");
	}

	ShaderCache::ShaderCache()
	{
		logger::debug("ShaderCache initialized with {} compiler threads", (int)compilationThreadCount);
		// (44j) Own thread rather than a pool task: it no longer occupies one of the compile slots.
		managementJthread = std::jthread([this, token = ssource.get_token()] { ManageCompilationSet(token); });
	}

	bool ShaderCache::UseFileWatcher() const
	{
		return useFileWatcher;
	}

	void ShaderCache::SetFileWatcher(bool value)
	{
		auto oldValue = useFileWatcher;
		useFileWatcher = value;
		if (useFileWatcher && !oldValue)
			StartFileWatcher();
		else if (!useFileWatcher && oldValue)
			StopFileWatcher();
	}

	void ShaderCache::StartFileWatcher()
	{
		logger::info("Starting FileWatcher");
		if (!fileWatcher) {
			fileWatcher = new efsw::FileWatcher();
			listener = new UpdateListener();
			// Add a folder to watch, and get the efsw::WatchID
			// Reporting the files and directories changes to the instance of the listener
			watchID = fileWatcher->addWatch("Data\\Shaders", listener, true);
			// Start watching asynchronously the directories
			fileWatcher->watch();
			std::string pathStr = "";
			for (auto path : fileWatcher->directories()) {
				pathStr += std::format("{}; ", path);
			}
			logger::debug("ShaderCache watching for changes in {}", pathStr);
			// (54o) Its own thread: the watch loop is not compile work, so it never holds one of the compile queue's slots (with one compiler
			// thread it would have left none, and a RunWork caller would wait forever). Detached: the loop ends when the watcher is switched off.
			std::thread([l = listener]() { l->processQueue(); }).detach();
		} else {
			logger::debug("ShaderCache already enabled");
		}
	}

	void ShaderCache::StopFileWatcher()
	{
		logger::info("Stopping FileWatcher");
		useFileWatcher = false;  // (54o) its own thread's loop (UpdateListener::processQueue) checks this and ends
		if (fileWatcher) {
			fileWatcher->removeWatch(watchID);
			fileWatcher = nullptr;
		}
		if (listener) {
			listener = nullptr;
		}
	}

	bool ShaderCache::UpdateShaderModifiedTime(const std::string& a_type, boolean a_forceUpdate)
	{
		if (!UseFileWatcher())
			return false;
		// Validate the shader type
		if (a_type.empty() || !magic_enum::enum_cast<RE::BSShader::Type>(a_type, magic_enum::case_insensitive).has_value()) {
			return false;  // Invalid type
		}

		std::lock_guard lockGuard(modifiedMapMutex);

		// Check for force update
		if (a_forceUpdate) {
			// Set an artificial timestamp far in the future (100 years)
			auto futureTime = std::chrono::system_clock::now() + std::chrono::hours(24 * 365 * 100);
			modifiedShaderMap.insert_or_assign(a_type, futureTime);
			return true;
		}

		// Otherwise, update with the actual file time
		std::filesystem::path filePath{ SIE::SShaderCache::GetShaderPath(a_type) };
		if (std::filesystem::exists(filePath)) {
			auto fileTime = std::chrono::clock_cast<std::chrono::system_clock>(std::filesystem::last_write_time(filePath));

			// Update only if timestamp has changed
			if (!modifiedShaderMap.contains(a_type) || modifiedShaderMap.at(a_type) != fileTime) {
				modifiedShaderMap.insert_or_assign(a_type, fileTime);
				return true;
			}
		}
		return false;
	}

	bool ShaderCache::ShaderModifiedSince(const std::string& a_type, std::chrono::system_clock::time_point a_current)
	{
		if (!UseFileWatcher())
			return false;
		// Validate the shader type
		if (a_type.empty() || !magic_enum::enum_cast<RE::BSShader::Type>(a_type, magic_enum::case_insensitive).has_value()) {
			return false;  // Invalid type
		}

		std::lock_guard lockGuard(modifiedMapMutex);

		// Check if the shader type exists in the map and if its modification time is newer than a_current
		return !modifiedShaderMap.empty() && modifiedShaderMap.contains(a_type) && modifiedShaderMap.at(a_type) > a_current;
	}

	RE::BSGraphics::VertexShader* ShaderCache::MakeAndAddVertexShader(const RE::BSShader& shader,
		uint32_t descriptor)
	{
		if (const auto shaderBlob =
				SShaderCache::CompileShader(ShaderClass::Vertex, shader, descriptor, isDiskCache)) {
			auto device = globals::d3d::device;

			auto newShader = SShaderCache::CreateVertexShader(*shaderBlob, shader,
				descriptor);

			std::lock_guard lockGuard(vertexShadersMutex);

			const auto result = device->CreateVertexShader(shaderBlob->GetBufferPointer(),
				newShader->byteCodeSize, nullptr, reinterpret_cast<ID3D11VertexShader**>(&newShader->shader));
			if (FAILED(result)) {
				logger::error("Failed to create vertex shader {}::{:X}",
					magic_enum::enum_name(shader.shaderType.get()), descriptor);
				if (newShader->shader != nullptr) {
					newShader->shader->Release();
				}
			} else {
				return vertexShaders[static_cast<size_t>(shader.shaderType.get())]
				    .insert_or_assign(descriptor, std::move(newShader))
				    .first->second.get();
			}
		}
		return nullptr;
	}

	RE::BSGraphics::PixelShader* ShaderCache::MakeAndAddPixelShader(const RE::BSShader& shader,
		uint32_t descriptor)
	{
		if (const auto shaderBlob =
				SShaderCache::CompileShader(ShaderClass::Pixel, shader, descriptor, isDiskCache)) {
			auto device = globals::d3d::device;

			auto newShader = SShaderCache::CreatePixelShader(*shaderBlob, shader,
				descriptor);

			std::lock_guard lockGuard(pixelShadersMutex);
			const auto result = device->CreatePixelShader(shaderBlob->GetBufferPointer(),
				shaderBlob->GetBufferSize(), nullptr, reinterpret_cast<ID3D11PixelShader**>(&newShader->shader));
			if (FAILED(result)) {
				logger::error("Failed to create pixel shader {}::{:X}",
					magic_enum::enum_name(shader.shaderType.get()),
					descriptor);
				if (newShader->shader != nullptr) {
					newShader->shader->Release();
				}
			} else {
				return pixelShaders[static_cast<size_t>(shader.shaderType.get())]
				    .insert_or_assign(descriptor, std::move(newShader))
				    .first->second.get();
			}
		}
		return nullptr;
	}

	RE::BSGraphics::ComputeShader* ShaderCache::MakeAndAddComputeShader(const RE::BSShader& shader,
		uint32_t descriptor)
	{
		if (const auto shaderBlob =
				SShaderCache::CompileShader(ShaderClass::Compute, shader, descriptor, isDiskCache)) {
			auto device = globals::d3d::device;

			auto newShader = SShaderCache::CreateComputeShader(*shaderBlob, shader,
				descriptor);

			std::lock_guard lockGuard(computeShadersMutex);
			const auto result = device->CreateComputeShader(shaderBlob->GetBufferPointer(),
				shaderBlob->GetBufferSize(), nullptr, reinterpret_cast<ID3D11ComputeShader**>(&newShader->shader));
			if (FAILED(result)) {
				logger::error("Failed to create pixel shader {}::{:X}",
					magic_enum::enum_name(shader.shaderType.get()),
					descriptor);
				if (newShader->shader != nullptr) {
					newShader->shader->Release();
				}
			} else {
				return computeShaders[static_cast<size_t>(shader.shaderType.get())]
				    .insert_or_assign(descriptor, std::move(newShader))
				    .first->second.get();
			}
		}
		return nullptr;
	}

	std::string ShaderCache::GetDefinesString(const RE::BSShader& shader, uint32_t descriptor)
	{
		std::array<D3D_SHADER_MACRO, 64> defines{};
		SIE::SShaderCache::GetShaderDefines(shader, descriptor, std::span{ defines });

		return SIE::SShaderCache::MergeDefinesString(defines, true);
	}

	uint64_t ShaderCache::GetCachedHitTasks()
	{
		return compilationSet.cacheHitTasks;
	}
	uint64_t ShaderCache::GetCompletedTasks()
	{
		return compilationSet.completedTasks;
	}
	uint64_t ShaderCache::GetFailedTasks()
	{
		return compilationSet.failedTasks;
	}

	uint64_t ShaderCache::GetTotalTasks()
	{
		return compilationSet.totalTasks;
	}
	void ShaderCache::IncCacheHitTasks()
	{
		compilationSet.cacheHitTasks++;
	}

	uint64_t ShaderCache::GetContentStoreHitTasks()
	{
		return compilationSet.contentStoreHitTasks;
	}
	void ShaderCache::IncContentStoreHitTasks()
	{
		compilationSet.contentStoreHitTasks++;
	}
	void ShaderCache::IncContentDedupeTasks()
	{
		compilationSet.contentDedupeTasks++;
	}
	void ShaderCache::IncDiskHitTasks()
	{
		compilationSet.diskHitTasks++;
	}
	void ShaderCache::IncCompiledTasks()
	{
		compilationSet.compiledTasks++;
	}

	CompilationSet::TypeStats& ShaderCache::GetTypeStats(RE::BSShader::Type a_type)
	{
		const auto index = std::min(static_cast<size_t>(a_type), compilationSet.typeStats.size() - 1);
		return compilationSet.typeStats[index];
	}

	void CompilationSet::TypeStats::Reset()
	{
		for (auto* counter : { &tasks, &diskHits, &storeHits, &shared, &compiled, &diskNs, &preprocessNs, &waitNs, &storeNs, &compileNs })
			counter->store(0, std::memory_order_relaxed);
	}

	void ShaderCache::ClearContentStore()
	{
		std::error_code ec;
		// Through the opened store, so the delete does not overlap one of its trims.
		if (auto* store = SShaderCache::g_openedContentStore.load())
			store->Clear(ec);
		else
			std::filesystem::remove_all(SShaderCache::ContentStorePath(), ec);
		if (ec)
			logger::warn("Failed to clear the shader content store: {}", ec.message());
		else
			logger::info("Cleared the shader content store");
	}

	void ShaderCache::ApplyContentStoreLimit()
	{
		auto* store = SShaderCache::g_openedContentStore.load();
		if (!store)
			return;
		const auto maxBytes = SShaderCache::ContentStoreMaxBytes();
		store->SetMaxBytes(maxBytes);
		// Walking and deleting can take a while on a large store; the store outlives the plugin, so detach.
		std::thread([store, maxBytes] { store->Trim(maxBytes); }).detach();
	}

	ShaderCache::ContentStoreUsage ShaderCache::GetContentStoreUsage()
	{
		const auto usage = Util::ShaderContentStore::MeasureUsage(SShaderCache::ContentStorePath());
		return { SShaderCache::ContentStoreDisplayPath(), usage.blobs, usage.bytes, SShaderCache::ContentStoreMaxBytes() };
	}

	bool ShaderCache::IsHideErrors()
	{
		return hideError;
	}

	void ShaderCache::ClearShaderMap(RE::BSShader::Type a_type)
	{
		std::string_view shaderTypeStr = magic_enum::enum_name(a_type);

		std::unique_lock lockM{ SIE::ShaderCache::mapMutex };
		logger::debug("Clearing shaderMap of {}", shaderTypeStr);
		for (auto it = shaderMap.begin(); it != shaderMap.end();) {
			const auto pos = it->first.find(':');
			const auto typeInKey = SIE::SShaderCache::TypeOfShaderFile(std::string_view(it->first).substr(0, pos));  // (54o) the one map
			if (typeInKey && *typeInKey == a_type) {
				it = shaderMap.erase(it);
			} else {
				++it;
			}
		}
	}

	void ShaderCache::InsertModifiedShaderMap(const std::string& a_shader, std::chrono::time_point<std::chrono::system_clock> a_time)
	{
		std::lock_guard lockGuard(modifiedMapMutex);
		modifiedShaderMap.insert_or_assign(a_shader, a_time);
	}

	std::chrono::time_point<std::chrono::system_clock> ShaderCache::GetModifiedShaderMapTime(const std::string& a_shader)
	{
		std::lock_guard lockGuard(modifiedMapMutex);
		return modifiedShaderMap.at(a_shader);
	}

	void ShaderCache::ToggleErrorMessages()
	{
		hideError = !hideError;
	}

	void ShaderCache::IterateShaderBlock(bool a_forward)
	{
		// Try to use active shaders list if available in developer mode
		if (globals::state->IsDeveloperMode()) {
			std::lock_guard lockActive(activeShadersMutex);
			if (!activeShaders.empty()) {
				// Build sorted list of active shader keys
				std::vector<std::string> keys;
				keys.reserve(activeShaders.size());
				for (const auto& [key, _] : activeShaders) {
					keys.push_back(key);
				}
				std::sort(keys.begin(), keys.end());

				// Find current position or start
				int currentIdx = -1;
				if (!blockedKey.empty()) {
					auto it = std::find(keys.begin(), keys.end(), blockedKey);
					if (it != keys.end()) {
						currentIdx = static_cast<int>(std::distance(keys.begin(), it));
					}
				}

				// Calculate next index
				int targetIdx = 0;
				if (currentIdx >= 0) {
					targetIdx = a_forward ? (currentIdx + 1) % static_cast<int>(keys.size()) : (currentIdx - 1 + static_cast<int>(keys.size())) % static_cast<int>(keys.size());
				} else {
					targetIdx = a_forward ? 0 : static_cast<int>(keys.size()) - 1;
				}

				blockedKey = keys[targetIdx];
				blockedKeyIndex = -2;  // Set to -2 for dev selections to distinguish from shaderMap indices
				blockedIDs.clear();
				logger::debug("Blocking active shader ({}/{}) {}", targetIdx + 1, keys.size(), blockedKey);
				return;
			}
		}

		// Fallback to original behavior with full shader map
		std::scoped_lock lockM{ mapMutex };
		auto targetIndex = a_forward ? 0 : shaderMap.size() - 1;           // default start or last element
		if (blockedKeyIndex >= 0 && shaderMap.size() > blockedKeyIndex) {  // grab next element
			targetIndex = (blockedKeyIndex + (a_forward ? 1 : -1)) % shaderMap.size();
		}
		auto index = 0;
		for (auto& [key, value] : shaderMap) {
			if (index++ == targetIndex) {
				blockedKey = key;
				blockedKeyIndex = -1;
				blockedIDs.clear();
				logger::debug("Blocking shader ({}/{}) {}", blockedKeyIndex + 1, shaderMap.size(), blockedKey);
				return;
			}
		}
	}

	void ShaderCache::DisableShaderBlocking()
	{
		blockedKey = "";
		blockedKeyIndex = -1;
		blockedIDs.clear();
		logger::debug("Stopped blocking shaders");
	}

	void ShaderCache::TrackActiveShader(ShaderClass shaderClass, const RE::BSShader& shader, uint32_t descriptor)
	{
		if (!globals::state->IsDeveloperMode())
			return;

		auto key = SIE::SShaderCache::GetShaderString(shaderClass, shader, descriptor, true);
		std::lock_guard lock(activeShadersMutex);

		auto& info = activeShaders[key];
		if (info.key.empty()) {
			// First time seeing this shader
			info.key = key;
			info.shaderType = shader.shaderType.get();
			info.shaderClass = shaderClass;
			info.descriptor = descriptor;

			// Construct disk path
			info.diskPath = SIE::SShaderCache::GetDiskCachePath(shaderClass, shader, descriptor);
		}

		info.isActive = true;
		info.drawCalls++;
		info.lastUsed = std::chrono::steady_clock::now();
	}

	void ShaderCache::ResetFrameShaderTracking()
	{
		if (!globals::state->IsDeveloperMode())
			return;

		std::lock_guard lock(activeShadersMutex);

		// Mark all shaders as inactive for this frame
		// Keep shaders that were used recently (within last 60 frames / ~1 second at 60fps)
		auto now = std::chrono::steady_clock::now();
		auto timeout = std::chrono::seconds(1);

		for (auto it = activeShaders.begin(); it != activeShaders.end();) {
			auto& info = it->second;
			info.isActive = false;
			info.drawCalls = 0;

			// Remove shaders that haven't been used recently
			if (now - info.lastUsed > timeout) {
				it = activeShaders.erase(it);
			} else {
				++it;
			}
		}
	}

	std::vector<ShaderCache::ActiveShaderInfo> ShaderCache::GetActiveShaders() const
	{
		std::lock_guard lock(activeShadersMutex);
		std::vector<ActiveShaderInfo> result;
		result.reserve(activeShaders.size());

		for (const auto& [key, info] : activeShaders) {
			result.push_back(info);
		}

		return result;
	}

	void ShaderCache::ManageCompilationSet(std::stop_token stoken)
	{
		managementThread = GetCurrentThread();
		SetThreadPriority(managementThread, THREAD_PRIORITY_BELOW_NORMAL);
		while (!stoken.stop_requested()) {
			const auto& task = compilationSet.WaitTake(stoken);
			if (!task.has_value())
				break;  // exit because thread told to end
			compilationPool.push_task(&ShaderCache::ProcessCompilationSet, this, stoken, task.value());
		}
	}

	void ShaderCache::ProcessCompilationSet(std::stop_token stoken, SIE::ShaderCompilationTask task)
	{
		// (54o) On a stop (process exit) a waiting caller is still released and the outstanding count still goes down.
		auto releaseOnStop = [&]() {
			if (const auto& work = task.GetWork()) {
				compilationSet.workOutstanding--;
				std::scoped_lock workLock(work->mutex);
				work->done = true;
				work->ok = false;
				work->cv.notify_all();
			}
		};
		if (stoken.stop_requested()) {
			releaseOnStop();
			return;
		}

		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
		t_compileThread = true;  // (54o) RunWork from here runs at once
		const bool ok = task.Perform();

		if (stoken.stop_requested()) {
			releaseOnStop();
			return;
		}

		compilationSet.Complete(task, ok);
	}

	ShaderCompilationTask::ShaderCompilationTask(ShaderClass aShaderClass,
		const RE::BSShader& aShader,
		uint32_t aDescriptor) :
		shaderClass(aShaderClass),
		shader(&aShader), descriptor(aDescriptor)
	{}

	ShaderCompilationTask::ShaderCompilationTask(Kind a_kind, std::shared_ptr<Work> a_work) :
		kind(a_kind), work(std::move(a_work))
	{
		static std::atomic<uint64_t> nextWorkId{ 1 };
		workId = nextWorkId.fetch_add(1, std::memory_order_relaxed);
	}

	bool ShaderCompilationTask::Perform() const
	{
		if (work) {
			// (54o) A Utility / RayTracing task.
			bool ok = false;
			try {
				ok = work->run && work->run();
			} catch (const std::exception& e) {
				logger::warn("[Precompile] {} threw: {}", work->name, e.what());
			} catch (...) {
				logger::warn("[Precompile] {} threw", work->name);
			}
			return ok;
		}
		if (shaderClass == ShaderClass::Vertex) {
			return ShaderCache::Instance().MakeAndAddVertexShader(*shader, descriptor) != nullptr;
		} else if (shaderClass == ShaderClass::Pixel) {
			return ShaderCache::Instance().MakeAndAddPixelShader(*shader, descriptor) != nullptr;
		} else if (shaderClass == ShaderClass::Compute) {
			return ShaderCache::Instance().MakeAndAddComputeShader(*shader, descriptor) != nullptr;
		}
		return false;
	}

	size_t ShaderCompilationTask::GetId() const
	{
		if (work)
			return (static_cast<size_t>(1) << 63) | workId;  // (54o) engine ids stay below bit 62 (class << 60, class <= 2)
		return descriptor + (static_cast<size_t>(shader->shaderType.underlying()) << 32) +
		       (static_cast<size_t>(shaderClass) << 60);
	}

	std::string ShaderCompilationTask::GetString() const
	{
		if (work)
			return work->name;
		return SIE::SShaderCache::GetShaderString(shaderClass, *shader, descriptor, true);
	}

	double ShaderCompilationTask::EstimateCostMs() const
	{
		// (54o) Only the order uses it: the queue takes the largest first across every kind (longest-processing-time order: the shortest
		// wall time when every task must finish). The work's own estimate (ray tracing: from the bytecode size); engine shaders: rough fxc times of
		// a cold cache (Lighting pixel shaders are the longest D3D11 compiles by far). A disk-cache hit costs milliseconds whatever the estimate.
		if (work)
			return work->costMs;
		const auto type = shader->shaderType.get();
		if (shaderClass == ShaderClass::Pixel)
			return type == RE::BSShader::Type::Lighting ? 3000.0 : (type == RE::BSShader::Type::Water || type == RE::BSShader::Type::Effect) ? 1200.0 : 600.0;
		if (shaderClass == ShaderClass::Vertex)
			return type == RE::BSShader::Type::Lighting ? 600.0 : 300.0;
		return 500.0;
	}

	bool ShaderCompilationTask::operator==(const ShaderCompilationTask& other) const
	{
		return GetId() == other.GetId();
	}

	void CompilationSet::IndexLocked(const ShaderCompilationTask& task)
	{
		// (54o) The priority index next to availableTasks (the set stays for the duplicate check): O(log n) per task, no scan under the lock.
		const double priority = task.IsUrgent() ? std::numeric_limits<double>::max() : task.EstimateCostMs();
		(task.GetKind() == ShaderCompilationTask::Kind::RayTracing && !task.IsUrgent() ? rayTracingOrder : order).emplace(priority, task);
	}

	CompilationSet::Order* CompilationSet::PickLocked()
	{
		// The first of each index is its highest priority; a ray tracing pipeline only below its cap.
		Order* best = order.empty() ? nullptr : &order;
		if (!rayTracingOrder.empty() && rayTracingInProgress < kMaxParallelPipelines && (!best || rayTracingOrder.begin()->first > order.begin()->first))
			best = &rayTracingOrder;
		return best;
	}

	std::optional<ShaderCompilationTask> CompilationSet::WaitTake(std::stop_token stoken)
	{
		std::unique_lock lock(compilationMutex);
		auto shaderCache = globals::shaderCache;
		Order* picked = nullptr;
		if (!conditionVariable.wait(
				lock, stoken,
				[this, &shaderCache, &picked]() {
					// check against all tasks in queue to trickle the work. It cannot be the active tasks count because the thread pool itself is maximum.
					// (44j) The management loop is no longer a pool task, so "<" keeps exactly N compiles in flight
					// (before: "<=" with the manager counted, i.e. N compiles plus the manager on N+1 pool threads).
					if (availableTasks.empty() || (int)shaderCache->compilationPool.get_tasks_total() >=
														(!shaderCache->backgroundCompilation ? shaderCache->compilationThreadCount : shaderCache->backgroundCompilationThreadCount))
						return false;
					picked = PickLocked();  // (54o) urgent first, then the largest; a ray tracing pipeline only below its cap
					return picked != nullptr;
				})) {
			/*Woke up because of a stop request. */
			return std::nullopt;
		}
		if (!shaderCache->IsCompiling()) {  // we just got woken up because there's a task, start clock
			QueryPerformanceCounter(&lastReset);
			lastCalculation = lastReset;
		}
		const ShaderCompilationTask chosen = picked->begin()->second;
		picked->erase(picked->begin());
		auto node = availableTasks.extract(chosen);
		auto& task = node.value();
		if (task.GetKind() == ShaderCompilationTask::Kind::RayTracing && !task.IsUrgent())
			++rayTracingInProgress;
		tasksInProgress.insert(std::move(node));
		return task;
	}

	void CompilationSet::Add(const ShaderCompilationTask& task)
	{
		std::unique_lock lock(compilationMutex);
		auto inProgressIt = tasksInProgress.find(task);
		auto processedIt = processedTasks.find(task);
		if (inProgressIt == tasksInProgress.end() && processedIt == processedTasks.end() && !globals::shaderCache->GetCompletedShader(task)) {
			auto [availableIt, wasAdded] = availableTasks.insert(task);
			if (wasAdded) {
				IndexLocked(task);
				totalTasks++;  // (54o) counted before a compile thread can take it (it was counted after the notify)
				kindTotal[static_cast<size_t>(ShaderCompilationTask::Kind::Engine)]++;
			}
			lock.unlock();
			if (wasAdded)
				conditionVariable.notify_one();
		}
	}

	void CompilationSet::AddWork(const ShaderCompilationTask& task)
	{
		// (54o) A Utility / RayTracing task (or a waited-for engine shader): its id is unique, so it is always new.
		{
			std::scoped_lock lock(compilationMutex);
			availableTasks.insert(task);
			IndexLocked(task);
			totalTasks++;
			kindTotal[static_cast<size_t>(task.GetKind())]++;
			workOutstanding++;
		}
		conditionVariable.notify_all();  // the urgent one may be the only task a free slot may take
	}

	void CompilationSet::CountInline(ShaderCompilationTask::Kind a_kind, bool a_ok)
	{
		std::scoped_lock lock(compilationMutex);
		totalTasks++;
		completedTasks++;
		kindTotal[static_cast<size_t>(a_kind)]++;
		kindDone[static_cast<size_t>(a_kind)]++;
		if (!a_ok)
			kindFailed[static_cast<size_t>(a_kind)]++;
	}

	void CompilationSet::Complete(const ShaderCompilationTask& task, bool a_ok)
	{
		auto& cache = ShaderCache::Instance();
		auto key = task.GetString();
		const auto& work = task.GetWork();
		// An engine shader is judged by its blob, as before; other work by its own result.
		const bool succeeded = work ? a_ok : cache.GetCompletedShader(task) != nullptr;

		bool shouldLogCompletion = false;
		double completionTimeMs = 0.0;

		// Perform all completion operations under one mutex acquisition
		{
			std::scoped_lock lock(compilationMutex);

			// Update task counters
			const auto kindIndex = static_cast<size_t>(task.GetKind());
			kindDone[kindIndex]++;
			if (succeeded) {
				logger::debug("Compiling Task succeeded: {}", key);
				completedTasks++;
			} else if (work) {
				// (54o) Not an engine shader: counted done (the bar moves on), failed per kind; its owner reports it (the error banner is the
				// engine shaders').
				logger::debug("Compiling Task failed: {}", key);
				completedTasks++;
				kindFailed[kindIndex]++;
			} else {
				logger::debug("Compiling Task failed: {}", key);
				failedTasks++;
				kindFailed[kindIndex]++;
			}
			if (work)
				workOutstanding--;
			if (task.GetKind() == ShaderCompilationTask::Kind::RayTracing && !task.IsUrgent() && rayTracingInProgress > 0)
				--rayTracingInProgress;

			// Update timing
			LARGE_INTEGER now;
			QueryPerformanceCounter(&now);
			totalTime.QuadPart += now.QuadPart - lastCalculation.QuadPart;
			lastCalculation = now;

			// Check if compilation is complete and set completion time if needed
			if (completionTime.load(std::memory_order_relaxed) == 0 && completedTasks + failedTasks >= totalTasks) {
				completionTime.store(now.QuadPart, std::memory_order_relaxed);
				completionTimeMs = static_cast<double>(now.QuadPart - lastReset.QuadPart) * 1000.0 / frequency.QuadPart;
				shouldLogCompletion = true;
			}

			// Update task tracking
			if (!work)
				processedTasks.insert(task);  // (54o) work ids are never reused: nothing to dedupe against
			tasksInProgress.erase(task);
		}

		if (work) {
			// (54o) A caller waiting for it (RunWork) goes on now.
			std::scoped_lock workLock(work->mutex);
			work->ok = a_ok;
			work->done = true;
			work->cv.notify_all();
		}

		// Log completion outside the lock
		if (shouldLogCompletion) {
			logger::debug("Compilation completed in {} ms", GetHumanTime(completionTimeMs));
			// (44j) One summary line so the log shows where the startup time went.
			auto& compileDedupe = SShaderCache::GetCompileDedupe();
			logger::info("Shader compile summary: {} tasks in {} ({:.1f} s): {} compiled, {} from content store, {} shared (dedupe), {} from disk cache, {} failed; {} threads{}",
				totalTasks.load(), GetHumanTime(completionTimeMs), completionTimeMs / 1000.0,
				compiledTasks.load(), contentStoreHitTasks.load(), contentDedupeTasks.load(), diskHitTasks.load(), failedTasks.load(),
				!globals::shaderCache->backgroundCompilation ? globals::shaderCache->compilationThreadCount : globals::shaderCache->backgroundCompilationThreadCount,
				globals::shaderCache->backgroundCompilation ? " (background)" : "");
			// (54o) Per kind of task in the one queue.
			logger::info("Shader compile summary by kind: engine shaders {} ({} failed), utility shaders {} ({} failed), ray tracing root signatures / pipelines {} ({} failed)",
				kindDone[0].load(), kindFailed[0].load(), kindDone[1].load(), kindFailed[1].load(), kindDone[2].load(), kindFailed[2].load());
			// (46j, B0) Per shader type: where the time went. Thread time summed over the workers, so it can exceed the wall time.
			for (size_t index = 0; index < typeStats.size(); ++index) {
				const auto& stats = typeStats[index];
				if (stats.tasks.load() == 0)
					continue;
				const auto seconds = [](const std::atomic<uint64_t>& a_ns) { return static_cast<double>(a_ns.load()) / 1e9; };
				logger::info("Shader compile summary [{}]: {} tasks: {} disk cache, {} content store, {} shared, {} compiled; thread time: disk {:.1f} s, preprocess {:.1f} s, store {:.1f} s, wait for shared {:.1f} s, compile {:.1f} s",
					magic_enum::enum_name(static_cast<RE::BSShader::Type>(index)), stats.tasks.load(),
					stats.diskHits.load(), stats.storeHits.load(), stats.shared.load(), stats.compiled.load(),
					seconds(stats.diskNs), seconds(stats.preprocessNs), seconds(stats.storeNs), seconds(stats.waitNs), seconds(stats.compileNs));
			}
			logger::debug("Compile dedupe:{} MiB retained, {} blobs over the retention cap", compileDedupe.RetainedBytes() >> 20, compileDedupe.DroppedBlobs());
			compileDedupe.Clear();
		}

		conditionVariable.notify_all();  // (54o) a slot, and maybe a ray tracing pipeline slot, came free
	}

	void CompilationSet::Clear()
	{
		std::scoped_lock lock(compilationMutex);
		// (54o) The Utility / RayTracing tasks are not entries of this cache: a Clear (a shader edit, a cleared cache) never drops them (callers
		// wait for them; the ray tracer counts them down). They stay queued / in progress and are the new totals.
		std::vector<ShaderCompilationTask> keptAvailable, keptInProgress;
		for (const auto& t : availableTasks)
			if (t.GetWork())
				keptAvailable.push_back(t);
		for (const auto& t : tasksInProgress)
			if (t.GetWork())
				keptInProgress.push_back(t);
		availableTasks.clear();
		order.clear();
		rayTracingOrder.clear();
		tasksInProgress.clear();
		processedTasks.clear();
		for (auto& k : kindTotal)
			k = 0;
		for (auto& k : kindDone)
			k = 0;
		for (auto& k : kindFailed)
			k = 0;
		for (auto& t : keptAvailable) {
			kindTotal[static_cast<size_t>(t.GetKind())]++;
			IndexLocked(t);
			availableTasks.insert(std::move(t));
		}
		for (auto& t : keptInProgress) {
			kindTotal[static_cast<size_t>(t.GetKind())]++;
			tasksInProgress.insert(std::move(t));
		}
		totalTasks = availableTasks.size() + tasksInProgress.size();
		completedTasks = 0;
		failedTasks = 0;
		cacheHitTasks = 0;
		diskHitTasks = 0;
		compiledTasks = 0;
		contentStoreHitTasks = 0;
		contentDedupeTasks = 0;
		for (auto& stats : typeStats)
			stats.Reset();
		SShaderCache::GetCompileDedupe().Clear();
		QueryPerformanceCounter(&lastReset);
		QueryPerformanceCounter(&lastCalculation);
		completionTime = { 0 };  // Reset completion time
		totalTime = { 0 };
	}

	std::string CompilationSet::GetHumanTime(double a_totalMs)
	{
		int milliseconds = static_cast<int>(a_totalMs);
		int seconds = milliseconds / 1000;
		int minutes = seconds / 60;
		seconds %= 60;
		int hours = minutes / 60;
		minutes %= 60;

		return fmt::format("{:02}:{:02}:{:02}", hours, minutes, seconds);
	}

	double CompilationSet::GetEta()
	{
		// For ETA calculation, we still use the active compilation time (totalTime)
		// because it reflects the actual work time, not wall-clock time
		double totalMs = static_cast<double>(totalTime.QuadPart) * 1000.0 / frequency.QuadPart;

		if (totalMs == 0.0) {
			return 0.0;  // Avoid division by zero
		}
		auto rate = completedTasks / totalMs;
		auto remaining = totalTasks - completedTasks - failedTasks;
		return std::max(remaining / rate, 0.0);
	}

	std::string CompilationSet::GetStatsString(bool a_timeOnly, bool a_elapsedOnly)
	{
		// Calculate elapsed time since compilation started
		LARGE_INTEGER currentTime;
		QueryPerformanceCounter(&currentTime);

		// Use completion time if compilation is finished, otherwise current time
		int64_t endTime = (completionTime.load(std::memory_order_relaxed) != 0) ? completionTime.load(std::memory_order_relaxed) : currentTime.QuadPart;
		double totalMs = static_cast<double>(endTime - lastReset.QuadPart) * 1000.0 / frequency.QuadPart;

		if (a_timeOnly) {
			if (a_elapsedOnly) {
				// Only elapsed
				return GetHumanTime(totalMs);
			} else {
				// Elapsed + estimated
				return fmt::format("{}/{}",
					GetHumanTime(totalMs),
					GetHumanTime(GetEta() + totalMs));
			}
		}

		return fmt::format("{}/{} (successful/total)\tfailed: {}\tcachehits: {}\tcompiled: {}\trestored: {}\nElapsed/Estimated Time: {}/{}",
			(std::uint64_t)completedTasks,
			(std::uint64_t)totalTasks,
			(std::uint64_t)failedTasks,
			(std::uint64_t)cacheHitTasks,
			(std::uint64_t)compiledTasks,
			(std::uint64_t)(contentStoreHitTasks + contentDedupeTasks),
			GetHumanTime(totalMs),
			GetHumanTime(GetEta() + totalMs));
	}

	void UpdateListener::UpdateCache(const std::filesystem::path& filePath, SIE::ShaderCache* cache, bool& clearCache, bool& fileDone)
	{
		// Extract file components
		const std::string extension = filePath.extension().string();
		const std::string shaderTypeString = filePath.stem().string();
		std::chrono::time_point<std::chrono::system_clock> modifiedTime{};
		auto shaderType = SIE::SShaderCache::TypeOfShaderFile(shaderTypeString);  // (54o) the one file -> type map (RunGrass, IS*)
		fileDone = true;
		// Check if the file exists and get its modified time
		if (std::filesystem::exists(filePath)) {
			modifiedTime = std::chrono::clock_cast<std::chrono::system_clock>(std::filesystem::last_write_time(filePath));
		} else {
			fileDone = true;
			return;
		}

		// Ensure the file is not a directory and is a valid shader file (.hlsl)
		std::string lowerExtension = extension;
		std::transform(lowerExtension.begin(), lowerExtension.end(), lowerExtension.begin(),
			[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		if (!std::filesystem::is_directory(filePath) && lowerExtension == ".hlsl") {
			// Update cache with the modified shader
			cache->InsertModifiedShaderMap(shaderType ? std::string(magic_enum::enum_name(*shaderType)) : shaderTypeString, modifiedTime);  // (54o) keyed as GetTypeFromShaderString reads it

			// Attempt to mark the shader for recompilation
			bool foundPath = cache->Clear(filePath.string());

			if (!foundPath) {
				// File was not found in the the map so check its shader type
				std::string parentDirName = filePath.parent_path().filename().string();
				std::transform(parentDirName.begin(), parentDirName.end(), parentDirName.begin(),
					[](unsigned char c) { return static_cast<char>(std::tolower(c)); });

				// Check if the parent directory name matches "shaders" in a case-insensitive way
				if (lowerExtension == ".hlsl" && parentDirName == "shaders" && shaderType.has_value()) {
					cache->Clear(shaderType.value());
				} else {
					// If it's not specifically handled, clear all cache
					clearCache = true;
				}
			}
		}
		// Indicate that file processing is not yet complete
		fileDone = false;
	}

	void UpdateListener::processQueue()
	{
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
		std::unique_lock lock(actionMutex, std::defer_lock);
		auto cache = globals::shaderCache;
		while (cache->UseFileWatcher()) {
			lock.lock();
			if (!queue.empty() && queue.size() == lastQueueSize) {
				bool clearCache = false;
				for (fileAction fAction : queue) {
					const std::filesystem::path filePath = std::filesystem::path(std::format("{}\\{}", fAction.dir, fAction.filename));
					bool fileDone = false;
					switch (fAction.action) {
					case efsw::Actions::Add:
						logger::debug("Detected Added path {}", filePath.string());
						UpdateCache(filePath, cache, clearCache, fileDone);
						break;
					case efsw::Actions::Delete:
						logger::debug("Detected Deleted path {}", filePath.string());
						break;
					case efsw::Actions::Modified:
						logger::debug("Detected Changed path {}", filePath.string());
						UpdateCache(filePath, cache, clearCache, fileDone);
						break;
					case efsw::Actions::Moved:
						logger::debug("Detected Moved path {}", filePath.string());
						break;
					default:
						logger::error("Filewatcher received invalid action {}", magic_enum::enum_name(fAction.action));
					}
					if (fileDone)
						continue;
				}
				if (clearCache) {
					cache->DeleteDiskCache(true);
					Util::ClearShaderObjects();  // (54o) an edited source: the session's utility shader objects are made again (the file watcher, a developer tool)
					cache->Clear();
				}
				queue.clear();
			}
			lastQueueSize = queue.size();
			lock.unlock();
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
		}
		queue.clear();
	}

	void UpdateListener::handleFileAction(efsw::WatchID watchid, const std::string& dir, const std::string& filename, efsw::Action action, std::string oldFilename)
	{
		std::lock_guard lock(actionMutex);
		if (queue.empty() || (queue.back().action != action && queue.back().filename != filename)) {
			// only add if not a duplicate; esfw is very spammy
			queue.push_back({ watchid, dir, filename, action, oldFilename });
		}
	}
}
