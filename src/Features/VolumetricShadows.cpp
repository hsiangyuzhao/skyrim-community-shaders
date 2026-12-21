#include "VolumetricShadows.h"
#include "Features/Upscaling/WorldCamera.h"  // (54o) the one world-camera read

#include "Deferred.h"
#include "Features/RayTracing.h"
#include "Features/Upscaling.h"
#include "Features/VolumetricLighting.h"
#include "Menu.h"
#include "State.h"
#include "Utils/ViewHistory.h"  // (stage C)
#include "Util.h"
#include "Utils/GpuTimers.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	VolumetricShadows::Settings,
	ParticleShadows,
	ForwardSoftShadows,
	MergeGodRayMaps,
	SoftSunShadows,  // (53b)
	SssContactOnly,
	SharpContactBaseFilter,
	RtMatchedPenumbraWidth,  // (53d)
	SssMapCasters)           // (53g)

bool VolumetricShadows::HasShaderDefine(RE::BSShader::Type shaderType)
{
	switch (shaderType) {
	case RE::BSShader::Type::Lighting:
	case RE::BSShader::Type::Effect:
		return true;
	default:
		return false;
	}
}

bool VolumetricShadows::ParticleShadowsActive() const
{
	return loaded && settings.ParticleShadows;
}

bool VolumetricShadows::ForwardSoftShadowsActive() const
{
	return loaded && settings.ForwardSoftShadows;
}

bool VolumetricShadows::WantsVsm() const
{
	return ParticleShadowsActive() || ForwardSoftShadowsActive();
}

bool VolumetricShadows::VsmValid() const
{
	if (lastBuildFrame == UINT32_MAX || !globals::state)
		return false;
	return globals::state->frameCount - lastBuildFrame <= 1u;
}

VolumetricShadows::CommonBufferData VolumetricShadows::GetCommonBufferData() const
{
	CommonBufferData data{};
	const bool valid = VsmValid();
	data.ParticleShadows = ParticleShadowsActive() && valid;
	data.ForwardSoftShadows = ForwardSoftShadowsActive() && valid;
	return data;
}

void VolumetricShadows::SetupResources()
{
	D3D11_SAMPLER_DESC samplerDesc = {};
	samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.MaxAnisotropy = 1;
	samplerDesc.MinLOD = 0;
	samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
	linearSampler = nullptr;
	DX::ThrowIfFailed(globals::d3d::device->CreateSamplerState(&samplerDesc, linearSampler.put()));

	// (53b) Soft Sun Shadows: the shadow-map Gathers (point, clamped) and the pass constants.
	samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
	pointSampler = nullptr;
	DX::ThrowIfFailed(globals::d3d::device->CreateSamplerState(&samplerDesc, pointSampler.put()));
	softSunCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<SoftSunCB>());

	CompileShaders();
}

void VolumetricShadows::CompileShaders()
{
	auto compile = [](const char* a_define) {
		return static_cast<ID3D11ComputeShader*>(Util::CompileShader(
			a_define[0] == 'D' ? L"Data\\Shaders\\VolumetricShadows\\DownsampleShadowCS.hlsl" : L"Data\\Shaders\\VolumetricShadows\\BlurShadowCS.hlsl",
			{ { a_define, "" } }, "cs_5_0"));
	};
	if (!downsampleMip0CS)
		downsampleMip0CS = compile("DOWNSAMPLE_SHADOW_MIP0");
	if (!downsampleMip1CS)
		downsampleMip1CS = compile("DOWNSAMPLE_SHADOW_MIP1");
	if (!blurHCS)
		blurHCS = compile("BLUR_HORIZONTAL");
	if (!blurVCS)
		blurVCS = compile("BLUR_VERTICAL");
	CompileSoftSunShaders();
}

void VolumetricShadows::ClearShaderCache()
{
	for (auto** cs : { &downsampleMip0CS, &downsampleMip1CS, &blurHCS, &blurVCS }) {
		if (*cs) {
			(*cs)->Release();
			*cs = nullptr;
		}
	}
	ReleaseSoftSunShaders();
	CompileShaders();
}

// ---------------------------------------------------------------------------------------------
// (53b) Soft Sun Shadows by Blocker Distance
// ---------------------------------------------------------------------------------------------

namespace
{
	constexpr uint32_t kSoftFlagSmoothTileRadius = 1u;  // SoftSunShadowsCS.hlsl
	constexpr uint32_t kSoftFlagFalloff = 2u;
	constexpr uint32_t kSoftFlagDebug = 4u;
	constexpr uint32_t kSoftFlagRtMatched = 8u;      // (53d) RT-Matched Penumbra Width
	constexpr float kSoftRtMatchedCapPx = 64.0f;     // (53d) its blur radius cap (full px)
	constexpr uint32_t kSoftDilateTiles = 8u;        // (53d) +-tiles of the dilated tiles: ceil(cap / 8), the cap's reach
	constexpr float kSoftMaxBlockerDistance = 4096.0f;  // units; Ray Tracing's blocker range (kBlockerRange)
	constexpr const wchar_t* kSoftSunShader = L"Data\\Shaders\\VolumetricShadows\\SoftSunShadowsCS.hlsl";
}

namespace
{
	// (A2) The soft-sun variants' define lists, one place for the compile and the game start's precompile. The blur carries the depth normal: its
	// new-path twin (RT_NEW_PATH: Common/SurfaceNormal.hlsli RtDepthNormal) when the game was started with Ray Tracing's Visibility Rules New
	// (latched at launch: the define never changes on a visible frame); otherwise the former lines.
	enum SoftSunVariant : std::uint32_t
	{
		kSoftTiles, kSoftBlurH, kSoftBlurV, kSoftUpsample, kSoftOverlay, kSoftDilateH, kSoftDilateV, kSoftVariantCount
	};
	std::vector<std::pair<const char*, const char*>> SoftSunDefines(std::uint32_t a_variant, bool a_oneRule)
	{
		std::vector<std::pair<const char*, const char*>> d;
		switch (a_variant) {
		case kSoftTiles: d = { { "SOFT_SUN_TILES", "" } }; break;
		case kSoftBlurH: d = { { "SOFT_SUN_BLUR", "" } }; break;
		case kSoftBlurV: d = { { "SOFT_SUN_BLUR", "" }, { "SOFT_SUN_VERTICAL", "" } }; break;
		case kSoftUpsample: d = { { "SOFT_SUN_UPSAMPLE", "" } }; break;
		case kSoftOverlay: d = { { "SOFT_SUN_OVERLAY", "" } }; break;
		case kSoftDilateH: d = { { "SOFT_SUN_DILATE", "" } }; break;
		default: d = { { "SOFT_SUN_DILATE", "" }, { "SOFT_SUN_VERTICAL", "" } }; break;
		}
		if (a_oneRule)
			d.emplace_back("HR_ONE_RULE", "");  // (stage C) History Reset: One Signal for All Effects on (before A2's RT_NEW_PATH, every caller alike)
		if ((a_variant == kSoftBlurH || a_variant == kSoftBlurV) && globals::features::rayTracing.loaded && globals::features::rayTracing.VisibilityContractCompiled())
			d.emplace_back("RT_NEW_PATH", "");
		return d;
	}
}

void VolumetricShadows::PrecompileAllVariants()
{
	// (A2) The one compile queue at the game start (Util::PrecompileShaderVariant), the same lists CompileSoftSunShaders asks for.
	if (globals::game::isVR)
		return;
	for (std::uint32_t v = 0; v < kSoftVariantCount; ++v)
		for (const bool oneRule : { false, true })  // (stage C) both History Reset builds
			Util::PrecompileShaderVariant(kSoftSunShader, SoftSunDefines(v, oneRule), "cs_5_0");
}

void VolumetricShadows::CompileSoftSunShaders()
{
	if (softSunCompileFailed || globals::game::isVR)
		return;
	// (stage C) The HR_ONE_RULE build (the one same-surface test in the penumbra filter) while History Reset: One Signal for All Effects is on;
	// both builds are made at the game start (PrecompileAllVariants), so a switch change takes the other made object.
	const bool oneRule = Util::ViewHistory::Enabled();
	if (softTilesCS && softSunOneRule != oneRule) {
		ReleaseSoftSunShaders();
		if (softSunCompileFailed)
			return;
	}
	softSunOneRule = oneRule;
	auto compile = [oneRule](std::uint32_t a_variant) {
		return static_cast<ID3D11ComputeShader*>(Util::CompileShader(kSoftSunShader, SoftSunDefines(a_variant, oneRule), "cs_5_0"));
	};
	if (!softTilesCS)
		softTilesCS = compile(kSoftTiles);
	if (!softBlurHCS)
		softBlurHCS = compile(kSoftBlurH);
	if (!softBlurVCS)
		softBlurVCS = compile(kSoftBlurV);
	if (!softUpsampleCS)
		softUpsampleCS = compile(kSoftUpsample);
	if (!softOverlayCS)
		softOverlayCS = compile(kSoftOverlay);
	if (!softDilateHCS)
		softDilateHCS = compile(kSoftDilateH);
	if (!softDilateVCS)
		softDilateVCS = compile(kSoftDilateV);
	if (!softTilesCS || !softBlurHCS || !softBlurVCS || !softUpsampleCS || !softDilateHCS || !softDilateVCS) {
		softSunCompileFailed = true;
		logger::warn("[VolumetricShadows] Soft Sun Shadows by Blocker Distance: a shader did not compile; the pass is off this session");
	}
}

void VolumetricShadows::ReleaseSoftSunShaders()
{
	for (auto** cs : { &softTilesCS, &softBlurHCS, &softBlurVCS, &softUpsampleCS, &softOverlayCS, &softDilateHCS, &softDilateVCS }) {
		if (*cs) {
			(*cs)->Release();
			*cs = nullptr;
		}
	}
	softSunCompileFailed = false;
}

bool VolumetricShadows::SoftSunWanted() const
{
	return loaded && settings.SoftSunShadows && !globals::game::isVR && !softSunCompileFailed && softTilesCS && softBlurHCS && softBlurVCS &&
	       softUpsampleCS && softDilateHCS && softDilateVCS && softSunCB;
}

bool VolumetricShadows::SoftSunRanThisFrame() const
{
	return loaded && globals::state && softSunFrame == globals::state->frameCount;
}

bool VolumetricShadows::SssContactOnlyThisFrame() const
{
	return settings.SssContactOnly && settings.SoftSunShadows && SoftSunRanThisFrame();
}

bool VolumetricShadows::SharpContactBaseActive() const
{
	return settings.SharpContactBaseFilter && SoftSunWanted() && softSunLastOk;
}

void VolumetricShadows::ReportSssContact(bool a_mapCasters)
{
	if (!globals::state)
		return;
	sssContactFrame = globals::state->frameCount;
	sssContactMapCasters = a_mapCasters;
}

bool VolumetricShadows::CascadeContactNumbers(int a_cascade, float& o_biasUnits, float& o_contactLength) const
{
	// The Screen Space Shadows contact variant's numbers (bend_sss_gpu.hlsli SssContactCascadeLength / SssContactLength), from the last
	// diagnostics read: bias = threshold x units per depth unit; L = (contact scale / 2) x (bias + h x texel), at least scale x the
	// constant bias (before the cascade blend and the fade).
	if (!softDiagValid || !softShadowDataValid || a_cascade < 0 || a_cascade > 2)
		return false;
	const float threshold = a_cascade == 0 ? softAlphaTestRef[1] : softAlphaTestRef[2];
	o_biasUnits = threshold * softDiag[a_cascade * 4 + 2];
	const float texel = 0.5f * (softDiag[a_cascade * 4] + softDiag[a_cascade * 4 + 1]);
	const float radius = softDiag[15] / (1.0f + static_cast<float>(a_cascade));
	const float halfWidth = SharpContactBaseActive() ? 2.0f : std::clamp(std::sqrt(1.703f * radius * radius + 1.0f), 1.0f, 4.0f);
	const auto pen = globals::features::rayTracing.GetSunPenumbraParams();
	o_contactLength = std::max(0.5f * pen.contactScale * (o_biasUnits + halfWidth * texel), pen.contactScale * pen.biasConstant);
	return true;
}

void VolumetricShadows::SkipSoftSun(const char* a_reason, bool a_keepSharpBase)
{
	softSunSkipReason = a_reason;
	if (!a_keepSharpBase)
		softSunLastOk = false;
}

bool VolumetricShadows::EnsureSoftSunResources(uint32_t a_width, uint32_t a_height, DXGI_FORMAT a_maskFormat)
{
	if (softTiles.texture && softAllocWidth == a_width && softAllocHeight == a_height && softMaskFormat == a_maskFormat)
		return true;
	for (auto* t : { &softTiles, &softHalf, &softHalfH, &softHalfOut, &softMaskTemp, &softDebug, &softWideH, &softWide })
		*t = {};
	softAllocWidth = softAllocHeight = 0;
	softBytes = 0;

	DXGI_FORMAT uavFormat = a_maskFormat;
	if (uavFormat == DXGI_FORMAT_R8G8B8A8_TYPELESS)
		uavFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
	if (uavFormat != DXGI_FORMAT_R8G8B8A8_UNORM && uavFormat != DXGI_FORMAT_B8G8R8A8_UNORM && uavFormat != DXGI_FORMAT_R16G16B16A16_FLOAT &&
		uavFormat != DXGI_FORMAT_R10G10B10A2_UNORM)
		return false;

	auto* device = globals::d3d::device;
	auto create = [&](SoftSunTexture& o_tex, uint32_t a_w, uint32_t a_h, DXGI_FORMAT a_format, DXGI_FORMAT a_viewFormat, bool a_srv, uint32_t a_bpp,
					  const char* a_name) {
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = std::max(a_w, 1u);
		desc.Height = std::max(a_h, 1u);
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = a_format;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = static_cast<UINT>(D3D11_BIND_UNORDERED_ACCESS) | (a_srv ? static_cast<UINT>(D3D11_BIND_SHADER_RESOURCE) : 0u);
		if (FAILED(device->CreateTexture2D(&desc, nullptr, o_tex.texture.put())))
			return false;
		Util::SetResourceName(o_tex.texture.get(), a_name);
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = a_viewFormat;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		if (FAILED(device->CreateUnorderedAccessView(o_tex.texture.get(), &uavDesc, o_tex.uav.put())))
			return false;
		if (a_srv) {
			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = a_viewFormat;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			srvDesc.Texture2D.MipLevels = 1;
			if (FAILED(device->CreateShaderResourceView(o_tex.texture.get(), &srvDesc, o_tex.srv.put())))
				return false;
		}
		softBytes += static_cast<uint64_t>(desc.Width) * desc.Height * a_bpp;
		return true;
	};
	const uint32_t hw = (a_width + 1) / 2, hh = (a_height + 1) / 2;
	// The formats of Ray Tracing's Penumbra denoiser (DenoiseTiles, DenoiseHalfIn / H / Denoised); the work texture is the mask's.
	const bool ok = create(softTiles, (a_width + 7) / 8, (a_height + 7) / 8, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, true, 8,
						"VolumetricShadows SoftSun Tiles") &&
	                create(softHalf, hw, hh, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_FLOAT, true, 4, "VolumetricShadows SoftSun HalfIn") &&
	                create(softHalfH, hw, hh, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_FLOAT, true, 4, "VolumetricShadows SoftSun HalfH") &&
	                create(softHalfOut, hw, hh, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_FLOAT, true, 4, "VolumetricShadows SoftSun Denoised") &&
	                create(softMaskTemp, a_width, a_height, a_maskFormat, uavFormat, false, 4, "VolumetricShadows SoftSun MaskTemp") &&
	                // (53d) RT-Matched Penumbra Width: the dilated tiles (float: distance sums over up to 17 x 17 tiles)
	                create(softWideH, (a_width + 7) / 8, (a_height + 7) / 8, DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT, true, 16,
						"VolumetricShadows SoftSun WideH") &&
	                create(softWide, (a_width + 7) / 8, (a_height + 7) / 8, DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT, true, 16,
						"VolumetricShadows SoftSun Wide");
	if (!ok) {
		for (auto* t : { &softTiles, &softHalf, &softHalfH, &softHalfOut, &softMaskTemp, &softWideH, &softWide })
			*t = {};
		softBytes = 0;
		return false;
	}
	softAllocWidth = a_width;
	softAllocHeight = a_height;
	softMaskFormat = a_maskFormat;
	logger::info("[VolumetricShadows] Soft Sun Shadows: work textures {}x{} (render resolution), {:.1f} MB", a_width, a_height,
		static_cast<double>(softBytes) / (1024.0 * 1024.0));
	return true;
}

bool VolumetricShadows::EnsureSoftSunDebug()
{
	if (softDebug.texture)
		return true;
	if (!softAllocWidth)
		return false;
	auto* device = globals::d3d::device;
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = softAllocWidth;
	desc.Height = softAllocHeight;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
	if (FAILED(device->CreateTexture2D(&desc, nullptr, softDebug.texture.put())) ||
		FAILED(device->CreateUnorderedAccessView(softDebug.texture.get(), nullptr, softDebug.uav.put())) ||
		FAILED(device->CreateShaderResourceView(softDebug.texture.get(), nullptr, softDebug.srv.put()))) {
		softDebug = {};
		return false;
	}
	Util::SetResourceName(softDebug.texture.get(), "VolumetricShadows SoftSun Debug");
	return true;
}

void VolumetricShadows::ReadSoftSunDiagnostics()
{
	auto* context = globals::d3d::context;
	for (uint32_t age = 1; age <= kDiagReadback; ++age) {
		const uint32_t slot = (softDiagWrite + kDiagReadback - age) % kDiagReadback;
		if (!(softDiagPending & (1u << slot)) || !softDiagStaging[slot])
			continue;
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(context->Map(softDiagStaging[slot].get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped))) {
			std::memcpy(softDiag, mapped.pData, sizeof(softDiag));
			context->Unmap(softDiagStaging[slot].get(), 0);
			softDiagValid = true;
			// (53g) The mask draw's constants copied at the same moment (AlphaTestRef: the cascades' depth thresholds).
			D3D11_MAPPED_SUBRESOURCE sdMapped{};
			if (softShadowDataStaging[slot] &&
				SUCCEEDED(context->Map(softShadowDataStaging[slot].get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &sdMapped))) {
				std::memcpy(softAlphaTestRef, static_cast<const char*>(sdMapped.pData) + offsetof(Deferred::PerGeometry, AlphaTestRef), sizeof(softAlphaTestRef));
				context->Unmap(softShadowDataStaging[slot].get(), 0);
				softShadowDataValid = true;
			}
			softDiagPending = 0;  // older copies are older than this one
			return;
		}
	}
}

void VolumetricShadows::SoftSunPrepass()
{
	if (settings.SoftSunShadows && softTilesCS && softSunOneRule != Util::ViewHistory::Enabled())
		CompileSoftSunShaders();  // (stage C) the other made build after a History Reset switch change
	if (!settings.SoftSunShadows) {
		SkipSoftSun("off", false);
		return;
	}
	if (!SoftSunWanted()) {
		SkipSoftSun(globals::game::isVR ? "not in VR" : "shader did not compile", false);
		return;
	}
	auto* state = globals::state;
	auto* deferred = globals::deferred;
	// The engine draws the sun's shadow mask only where there is a sun (exteriors, interiors with Interior Sun): without this frame's
	// draw there is nothing to soften (and nothing the Sharp Contact Base Filter bit could have touched).
	if (!deferred->engineShadowMap || deferred->engineShadowFrame != state->frameCount || !deferred->perShadow || !deferred->perShadow->srv) {
		SkipSoftSun("no sun shadow mask this frame", true);
		return;
	}

	auto* renderer = globals::game::renderer;
	auto& mask = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kSHADOW_MASK];
	auto depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
	if (!mask.texture || !mask.SRV || !depth.depthSRV) {
		SkipSoftSun("shadow mask or depth not available", false);
		return;
	}
	D3D11_TEXTURE2D_DESC maskDesc{};
	mask.texture->GetDesc(&maskDesc);
	const float2 renderSize = Util::ConvertToDynamic(state->screenSize);
	const uint32_t width = std::min<uint32_t>(static_cast<uint32_t>(renderSize.x), maskDesc.Width);
	const uint32_t height = std::min<uint32_t>(static_cast<uint32_t>(renderSize.y), maskDesc.Height);
	if (width < 8 || height < 8) {
		SkipSoftSun("render size not known", false);
		return;
	}
	// Work textures at the upscaler's render allocation (the largest render size of its mode), never smaller than this frame's.
	const auto [allocW, allocH] = globals::features::upscaling.GetRenderAllocSize(false);
	const uint32_t texW = std::max(std::min(allocW, maskDesc.Width), width), texH = std::max(std::min(allocH, maskDesc.Height), height);
	if (!EnsureSoftSunResources(texW, texH, maskDesc.Format)) {
		SkipSoftSun("work textures could not be made (shadow mask format)", false);
		return;
	}
	auto* device = globals::d3d::device;
	if (!softDiagBuffer) {
		D3D11_BUFFER_DESC bd{};
		bd.ByteWidth = sizeof(softDiag);
		bd.Usage = D3D11_USAGE_DEFAULT;
		bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
		bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		bd.StructureByteStride = 16;
		D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
		ud.Format = DXGI_FORMAT_UNKNOWN;
		ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		ud.Buffer.NumElements = 4;
		D3D11_BUFFER_DESC sd = bd;
		sd.Usage = D3D11_USAGE_STAGING;
		sd.BindFlags = 0;
		sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		bool ok = SUCCEEDED(device->CreateBuffer(&bd, nullptr, softDiagBuffer.put())) &&
		          SUCCEEDED(device->CreateUnorderedAccessView(softDiagBuffer.get(), &ud, softDiagUAV.put()));
		for (auto& staging : softDiagStaging)
			ok = ok && SUCCEEDED(device->CreateBuffer(&sd, nullptr, staging.put()));
		// (53g) Same-shape staging copies of Deferred::perShadow (diagnostics: the cascades' depth thresholds).
		D3D11_BUFFER_DESC ssd = deferred->perShadow->desc;
		ssd.Usage = D3D11_USAGE_STAGING;
		ssd.BindFlags = 0;
		ssd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		ssd.MiscFlags = 0;  // as the D3D11 BasicCompute11 read-back of a structured buffer
		ssd.StructureByteStride = 0;
		for (auto& staging : softShadowDataStaging)
			ok = ok && SUCCEEDED(device->CreateBuffer(&ssd, nullptr, staging.put()));
		if (!ok) {
			softDiagBuffer = nullptr;
			softDiagUAV = nullptr;
			for (auto& staging : softDiagStaging)
				staging = nullptr;
			for (auto& staging : softShadowDataStaging)
				staging = nullptr;
		}
	}
	const bool debug = softSunDebugView && softOverlayCS && EnsureSoftSunDebug();

	// The sun's Penumbra denoiser parameters (Ray Tracing's tier in effect, its one sun-size slider), read with Ray Tracing off too.
	const auto pen = globals::features::rayTracing.GetSunPenumbraParams();
	SoftSunCB cb{};
	const auto& invViewProj = UpscalingCamera::GetDepthCamera().frameBuffer->GetCameraViewProjInverse(0);  // (54r F5) the depth prepass's projection
	static_assert(sizeof(invViewProj) == sizeof(cb.InvViewProj));
	std::memcpy(cb.InvViewProj, &invViewProj, sizeof(cb.InvViewProj));
	const bool rtMatched = settings.RtMatchedPenumbraWidth;  // (53d)
	cb.Size[0] = width;
	cb.Size[1] = height;
	cb.Size[2] = kSoftFlagSmoothTileRadius | (pen.falloff ? kSoftFlagFalloff : 0u) | (debug ? kSoftFlagDebug : 0u) | (rtMatched ? kSoftFlagRtMatched : 0u);
	cb.Size[3] = kSoftDilateTiles;
	cb.Penumbra[0] = pen.tanCone;
	cb.Penumbra[1] = pen.maxRadiusPx;
	cb.Penumbra[2] = static_cast<float>(pen.taps);
	cb.Penumbra[3] = kSoftMaxBlockerDistance;
	cb.Falloff[0] = pen.falloffStart;
	cb.Falloff[1] = pen.falloffEnd;
	cb.Falloff[2] = pen.farScale;
	cb.Falloff[3] = kSoftRtMatchedCapPx;
	softSunCB->Update(cb);
	softLastConeDegrees = pen.coneDegrees;
	softLastMaxRadius = rtMatched ? kSoftRtMatchedCapPx : pen.maxRadiusPx;
	softLastTaps = rtMatched ? 16u : pen.taps;
	softLastRtMatched = rtMatched;

	auto* context = globals::d3d::context;
	auto timers = Util::GpuPassTimers::GetSingleton();
	timers->Begin(Util::GpuBucket::SoftSunShadows);
	if (state->FrameAnnotationsOn())
		state->BeginPerfEvent("Soft Sun Shadows");

	ID3D11Buffer* cbs[1] = { softSunCB->CB() };
	context->CSSetConstantBuffers(0, 1, cbs);
	ID3D11SamplerState* samplers[1] = { pointSampler.get() };
	context->CSSetSamplers(0, 1, samplers);
	ID3D11ShaderResourceView* nullSrvs[4]{};
	ID3D11UnorderedAccessView* nullUavs[3]{};
	const UINT gx = (width + 7) / 8, gy = (height + 7) / 8;
	const UINT hx = ((width + 1) / 2 + 7) / 8, hy = ((height + 1) / 2 + 7) / 8;
	const UINT tx = (gx + 7) / 8, ty = (gy + 7) / 8;

	// 1. Blocker distances, tiles and the half-resolution input (+ the cascade texel sizes for the diagnostics).
	{
		ID3D11ShaderResourceView* srvs[4] = { depth.depthSRV, mask.SRV, deferred->engineShadowMap.get(), deferred->perShadow->srv.get() };
		ID3D11UnorderedAccessView* uavs[3] = { softTiles.uav.get(), softHalf.uav.get(), softDiagUAV.get() };
		context->CSSetShaderResources(0, 4, srvs);
		context->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
		context->CSSetShader(softTilesCS, nullptr, 0);
		context->Dispatch(gx, gy, 1);
		context->CSSetUnorderedAccessViews(0, 3, nullUavs, nullptr);
		context->CSSetShaderResources(0, 4, nullSrvs);
	}
	// 1b. (53d) RT-Matched Penumbra Width: the tiles over +-kSoftDilateTiles tiles, horizontal then vertical (tile grid).
	if (rtMatched) {
		for (int pass = 0; pass < 2; ++pass) {
			ID3D11ShaderResourceView* srv = pass == 0 ? softTiles.srv.get() : softWideH.srv.get();
			ID3D11UnorderedAccessView* uav = pass == 0 ? softWideH.uav.get() : softWide.uav.get();
			context->CSSetShaderResources(0, 1, &srv);
			context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			context->CSSetShader(pass == 0 ? softDilateHCS : softDilateVCS, nullptr, 0);
			context->Dispatch(tx, ty, 1);
			context->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
			context->CSSetShaderResources(0, 1, nullSrvs);
		}
	}
	// 2. / 3. Ray Tracing's penumbra filter (this pass's copy), horizontal then vertical, at half resolution; (53d) t3 the dilated tiles.
	{
		ID3D11ShaderResourceView* srvs[4] = { softHalf.srv.get(), depth.depthSRV, softTiles.srv.get(), rtMatched ? softWide.srv.get() : nullptr };
		ID3D11UnorderedAccessView* uav = softHalfH.uav.get();
		context->CSSetShaderResources(0, 4, srvs);
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->CSSetShader(softBlurHCS, nullptr, 0);
		context->Dispatch(hx, hy, 1);
		context->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
		context->CSSetShaderResources(0, 4, nullSrvs);
	}
	{
		ID3D11ShaderResourceView* srvs[3] = { softHalfH.srv.get(), depth.depthSRV, softTiles.srv.get() };
		ID3D11UnorderedAccessView* uav = softHalfOut.uav.get();
		context->CSSetShaderResources(0, 3, srvs);
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->CSSetShader(softBlurVCS, nullptr, 0);
		context->Dispatch(hx, hy, 1);
		context->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
		context->CSSetShaderResources(0, 3, nullSrvs);
	}
	// 4. Upsample into the work texture (red = the softened sun mask, green / blue / alpha copied), then over the mask's render area.
	{
		ID3D11ShaderResourceView* srvs[4] = { depth.depthSRV, mask.SRV, softHalfOut.srv.get(), deferred->perShadow->srv.get() };
		ID3D11UnorderedAccessView* uavs[2] = { softMaskTemp.uav.get(), debug ? softDebug.uav.get() : nullptr };
		context->CSSetShaderResources(0, 4, srvs);
		context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
		context->CSSetShader(softUpsampleCS, nullptr, 0);
		context->Dispatch(gx, gy, 1);
		context->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);
		context->CSSetShaderResources(0, 4, nullSrvs);
	}
	context->CSSetShader(nullptr, nullptr, 0);
	ID3D11SamplerState* nullSampler = nullptr;
	context->CSSetSamplers(0, 1, &nullSampler);
	ID3D11Buffer* nullCb = nullptr;
	context->CSSetConstantBuffers(0, 1, &nullCb);

	D3D11_BOX box{ 0, 0, 0, width, height, 1 };
	context->CopySubresourceRegion(mask.texture, 0, 0, 0, 0, softMaskTemp.texture.get(), 0, &box);

	if (state->FrameAnnotationsOn())
		state->EndPerfEvent();
	timers->End(Util::GpuBucket::SoftSunShadows);

	// Diagnostics: this frame's numbers into a staging slot, an older slot read back without waiting.
	if (softDiagBuffer) {
		ReadSoftSunDiagnostics();
		context->CopyResource(softDiagStaging[softDiagWrite].get(), softDiagBuffer.get());
		if (softShadowDataStaging[softDiagWrite])  // (53g)
			context->CopyResource(softShadowDataStaging[softDiagWrite].get(), deferred->perShadow->resource.get());
		softDiagPending |= 1u << softDiagWrite;
		softDiagWrite = (softDiagWrite + 1) % kDiagReadback;
	}

	softSunFrame = state->frameCount;
	if (debug)
		softDebugFrame = state->frameCount;
	softLastWidth = width;
	softLastHeight = height;
	++softSunRuns;
	softSunLastOk = true;
	softSunSkipReason = "";
}

void VolumetricShadows::DrawSoftSunDebugOverlay()
{
	if (!softSunDebugView || !softOverlayCS || !softDebug.srv || !globals::state || softDebugFrame != globals::state->frameCount || !softSunCB)
		return;
	auto* renderer = globals::game::renderer;
	const auto& main = renderer->GetRuntimeData().renderTargets[globals::deferred->forwardRenderTargets[0]];
	if (!main.UAV)
		return;
	auto* context = globals::d3d::context;
	ID3D11Buffer* cbs[1] = { softSunCB->CB() };
	ID3D11ShaderResourceView* srvs[1] = { softDebug.srv.get() };
	ID3D11UnorderedAccessView* uavs[1] = { main.UAV };
	context->CSSetConstantBuffers(0, 1, cbs);
	context->CSSetShaderResources(0, 1, srvs);
	context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
	context->CSSetShader(softOverlayCS, nullptr, 0);
	context->Dispatch((softLastWidth + 7) / 8, (softLastHeight + 7) / 8, 1);
	ID3D11ShaderResourceView* nullSrvs[1]{};
	ID3D11UnorderedAccessView* nullUavs[1]{};
	ID3D11Buffer* nullCb[1]{};
	context->CSSetShaderResources(0, 1, nullSrvs);
	context->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
	context->CSSetConstantBuffers(0, 1, nullCb);
	context->CSSetShader(nullptr, nullptr, 0);
}

nlohmann::json VolumetricShadows::SoftSunJson() const
{
	json j;
	j["enabled"] = settings.SoftSunShadows;
	j["sss_contact_only"] = settings.SssContactOnly;
	j["sss_map_casters"] = settings.SssMapCasters;  // (53g)
	j["sss_contact_this_frame"] = globals::state && sssContactFrame == globals::state->frameCount;
	j["sss_contact_decided_by"] = sssContactFrame == UINT32_MAX ? "not run" : (sssContactMapCasters ? "shadow-map casters" : "mask gate (53d)");
	j["sharp_contact_base_filter"] = settings.SharpContactBaseFilter;
	j["sharp_contact_base_filter_bit"] = SharpContactBaseActive();
	j["rt_matched_penumbra_width"] = settings.RtMatchedPenumbraWidth;  // (53d)
	j["rt_matched_last_run"] = softLastRtMatched;
	j["dilate_tiles"] = kSoftDilateTiles;
	j["ran_this_frame"] = SoftSunRanThisFrame();
	j["runs"] = softSunRuns;
	j["skip_reason"] = softSunSkipReason;
	j["compile_failed"] = softSunCompileFailed;
	j["render_size"] = { softLastWidth, softLastHeight };
	j["work_texture_size"] = { softAllocWidth, softAllocHeight };
	j["work_mb"] = static_cast<double>(softBytes) / (1024.0 * 1024.0);
	j["sun_size_deg"] = softLastConeDegrees;
	j["max_radius_px"] = softLastMaxRadius;
	j["taps_per_side"] = softLastTaps;
	j["gpu_ms"] = Util::GpuPassTimers::GetSingleton()->LastSampleMs(Util::GpuBucket::SoftSunShadows);
	if (softDiagValid) {
		// Per cascade, from its matrix: texel size in game units (x / y) and game units per shadow depth unit.
		json cascades = json::array();
		const int count = std::clamp(static_cast<int>(softDiag[12] + 0.5f), 0, 3);
		for (int c = 0; c < count; ++c) {
			json entry = { { "texel_units_x", softDiag[c * 4] }, { "texel_units_y", softDiag[c * 4 + 1] }, { "units_per_depth", softDiag[c * 4 + 2] } };
			float biasUnits = 0.0f, contactLength = 0.0f;
			if (CascadeContactNumbers(c, biasUnits, contactLength)) {  // (53g)
				entry["bias_units"] = biasUnits;
				entry["sss_contact_length_units"] = contactLength;
			}
			cascades.push_back(std::move(entry));
		}
		j["cascades"] = std::move(cascades);
		if (softShadowDataValid)
			j["alpha_test_ref"] = { softAlphaTestRef[0], softAlphaTestRef[1], softAlphaTestRef[2], softAlphaTestRef[3] };
		j["shadow_map_size"] = softDiag[13];
		j["shadow_map_slices"] = softDiag[14];
		j["mask_filter_radius_texels"] = softDiag[15];
	}
	return j;
}

void VolumetricShadows::EnsureTextures()
{
	if (vsmTexture)
		return;

	auto device = globals::d3d::device;

	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = kVsmSize;
	desc.Height = kVsmSize;
	desc.MipLevels = 2;
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_R16G16_UNORM;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

	auto makeViews = [&](winrt::com_ptr<ID3D11Texture2D>& o_tex, winrt::com_ptr<ID3D11ShaderResourceView>(&o_mipSrv)[2],
						 winrt::com_ptr<ID3D11UnorderedAccessView>(&o_mipUav)[2], const char* a_name) {
		DX::ThrowIfFailed(device->CreateTexture2D(&desc, nullptr, o_tex.put()));
		Util::SetResourceName(o_tex.get(), a_name);
		for (uint32_t mip = 0; mip < 2; ++mip) {
			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = desc.Format;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			srvDesc.Texture2D.MostDetailedMip = mip;
			srvDesc.Texture2D.MipLevels = 1;
			DX::ThrowIfFailed(device->CreateShaderResourceView(o_tex.get(), &srvDesc, o_mipSrv[mip].put()));

			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			uavDesc.Format = desc.Format;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			uavDesc.Texture2D.MipSlice = mip;
			DX::ThrowIfFailed(device->CreateUnorderedAccessView(o_tex.get(), &uavDesc, o_mipUav[mip].put()));
		}
	};

	makeViews(vsmTexture, vsmMipSRV, vsmMipUAV, "VolumetricShadows::VSM");
	makeViews(blurTexture, blurMipSRV, blurMipUAV, "VolumetricShadows::BlurTemp");

	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Format = desc.Format;
	srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
	srvDesc.Texture2D.MostDetailedMip = 0;
	srvDesc.Texture2D.MipLevels = 2;
	DX::ThrowIfFailed(device->CreateShaderResourceView(vsmTexture.get(), &srvDesc, vsmSRV.put()));
}

void VolumetricShadows::BindVsm(ID3D11ShaderResourceView* a_srv)
{
	globals::d3d::context->PSSetShaderResources(kVsmSlot, 1, &a_srv);
}

void VolumetricShadows::OnShadowCapture(ID3D11ShaderResourceView* a_shadowMap)
{
	// Interiors without Interior Sun have no sun cascades to speak of; the shaders gate on
	// !InInterior as well (upstream e214c451f's C++ half: do not build from a stale map).
	const bool interior = Util::IsInterior();
	if (!WantsVsm() || !a_shadowMap || interior) {
		BindVsm(nullptr);
		return;
	}

	if (!downsampleMip0CS || !downsampleMip1CS || !blurHCS || !blurVCS) {
		BindVsm(nullptr);
		return;
	}

	// One build per frame, however many shadow-mask draws the engine issues.
	if (lastBuildFrame == globals::state->frameCount && vsmSRV) {
		BindVsm(vsmSRV.get());
		return;
	}

	winrt::com_ptr<ID3D11Resource> shadowResource;
	a_shadowMap->GetResource(shadowResource.put());
	auto shadowTexture = shadowResource.try_as<ID3D11Texture2D>();
	if (!shadowTexture) {
		BindVsm(nullptr);
		return;
	}
	D3D11_TEXTURE2D_DESC srcDesc{};
	shadowTexture->GetDesc(&srcDesc);
	// Two cascades are packed into mips 0/1; the downsample reduces 2x per thread and up to
	// 8x more per group, so the source has to be at least 2x the VSM.
	if (srcDesc.ArraySize < 2 || srcDesc.Width < kVsmSize * 2 || srcDesc.Width != srcDesc.Height) {
		BindVsm(nullptr);
		return;
	}
	sourceWidth = srcDesc.Width;

	EnsureTextures();

	auto context = globals::d3d::context;

	// The god-ray maps (vanilla Volumetric Lighting's own sun shadow maps) are only re-rendered
	// while vanilla VL runs; otherwise they hold whatever the last VL frame left behind. Fall
	// back to the cascade array itself, for which min(a, a) = a.
	ID3D11ShaderResourceView* godRaySrv = a_shadowMap;
	usedGodRayMaps = false;
	if (settings.MergeGodRayMaps && globals::features::volumetricLighting.IsVanillaVLRunning()) {
		auto& esram = globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM];
		if (esram.depthSRV && esram.texture) {
			D3D11_TEXTURE2D_DESC esramDesc{};
			esram.texture->GetDesc(&esramDesc);
			if (esramDesc.ArraySize >= 2) {
				godRaySrv = esram.depthSRV;
				usedGodRayMaps = true;
			}
		}
	}

	auto timers = Util::GpuPassTimers::GetSingleton();
	timers->Begin(Util::GpuBucket::VolumetricShadows);

	ID3D11ShaderResourceView* srvs[2]{ a_shadowMap, godRaySrv };
	context->CSSetShaderResources(0, 2, srvs);
	ID3D11SamplerState* sampler = linearSampler.get();
	context->CSSetSamplers(0, 1, &sampler);

	// Each group covers 16x16 source texels (8x8 threads gathering 2x2).
	const uint32_t groups = srcDesc.Width / 16;

	ID3D11UnorderedAccessView* uav = vsmMipUAV[0].get();
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
	context->CSSetShader(downsampleMip0CS, nullptr, 0);
	context->Dispatch(groups, groups, 1);

	uav = vsmMipUAV[1].get();
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
	context->CSSetShader(downsampleMip1CS, nullptr, 0);
	context->Dispatch(groups, groups, 1);

	ID3D11ShaderResourceView* nullSrvs[2]{};
	ID3D11UnorderedAccessView* nullUav = nullptr;
	context->CSSetShaderResources(0, 2, nullSrvs);
	context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);

	// 11-tap separable Gaussian, per mip: VSM -> temp (horizontal), temp -> VSM (vertical).
	constexpr uint32_t kGroup = 128;
	for (uint32_t mip = 0; mip < 2; ++mip) {
		const uint32_t size = kVsmSize >> mip;

		ID3D11ShaderResourceView* srv = vsmMipSRV[mip].get();
		uav = blurMipUAV[mip].get();
		context->CSSetShaderResources(0, 1, &srv);
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->CSSetShader(blurHCS, nullptr, 0);
		context->Dispatch((size + kGroup - 1) / kGroup, size, 1);
		context->CSSetShaderResources(0, 1, nullSrvs);
		context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);

		srv = blurMipSRV[mip].get();
		uav = vsmMipUAV[mip].get();
		context->CSSetShaderResources(0, 1, &srv);
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->CSSetShader(blurVCS, nullptr, 0);
		context->Dispatch(size, (size + kGroup - 1) / kGroup, 1);
		context->CSSetShaderResources(0, 1, nullSrvs);
		context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
	}

	ID3D11SamplerState* nullSampler = nullptr;
	context->CSSetSamplers(0, 1, &nullSampler);
	context->CSSetShader(nullptr, nullptr, 0);

	timers->End(Util::GpuBucket::VolumetricShadows);

	lastBuildFrame = globals::state->frameCount;
	BindVsm(vsmSRV.get());
}

void VolumetricShadows::DrawSettings()
{
	ImGui::SeparatorText("Sun Shadow on Effects");

	ImGui::Checkbox("Smoke & Particles Receive Sun Shadow", &settings.ParticleShadows);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text(
			"Smoke, steam, mist and other lit see-through effects get darker where they pass into\n"
			"the shadow of a building, tree or cliff, instead of glowing in full sunlight.\n"
			"Cheap: one small blurred shadow map per frame.");

	ImGui::Checkbox("Soft Sun Shadow on Forward Objects", &settings.ForwardSoftShadows);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text(
			"Off by default. Objects drawn without the screen shadow mask (glass, some hair and\n"
			"alpha-blended meshes) normally use a sharp 16-sample shadow lookup. On: they use the\n"
			"same soft blurred shadow map as smoke. Cheaper and softer, but it can let a little\n"
			"light through where an object touches the thing shadowing it, and small shadows\n"
			"(thin branches) get washed out.");

	// (53b) Soft sun shadows from the shadow map: the penumbra of Ray Tracing's Penumbra denoiser.
	ImGui::SeparatorText("Sun Shadow Map");
	ImGui::Checkbox("Soft Sun Shadows by Blocker Distance", &settings.SoftSunShadows);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text(
			"On (default): the sun's shadow-map shadows get soft edges that widen with the distance to what casts them, like the\n"
			"ray-traced sun shadows: leaf shadows from high branches land as soft, steady dapple instead of sharp, shimmering specks;\n"
			"feet, rock bases and posts stay sharp; no softness step where the near and far shadow maps meet. Works with Ray Tracing\n"
			"on (for everything left to the shadow map) and off. How soft: Ray Tracing > Sun Shadows > Shadow Edge Softness (sun size),\n"
			"one setting for both. Water, particles and glass keep their own shadow softness. About 0.3-0.5 ms.");
	ImGui::Indent();
	ImGui::BeginDisabled(!settings.SoftSunShadows);
	ImGui::Checkbox("Screen Space Shadows: Contact Only", &settings.SssContactOnly);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text(
			"On (default), while the sun is not ray traced: for anything the sun's shadow map also holds (trees, rocks, buildings), Screen\n"
			"Space Shadows only add the small shadow right where it touches -- as long as the gap the shadow map itself loses there -- so\n"
			"they do not put sharp leaf shadows over the soft ones. Things the shadow map does not hold (the ground and hills, thin\n"
			"twigs and grass blades, everything beyond the shadow map's range) keep their full Screen Space Shadows, near and far alike.\n"
			"Off: Screen Space Shadows everywhere at full length (as before 53b). With the sun ray traced: no change.");
	ImGui::Indent();
	ImGui::BeginDisabled(!settings.SssContactOnly);
	ImGui::Checkbox("Decide by Shadow-Map Casters", &settings.SssMapCasters);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text(
			"On (default): Contact Only looks up every shadow-casting thing in the sun's shadow map; only what the map holds is cut back\n"
			"to its contact shadow, by a length that follows the shadow map's own detail at that distance -- so the split between the soft\n"
			"shadow map and Screen Space Shadows looks the same up close and 40 m away. Off: the 53d rule (cut by how dark the shadow\n"
			"map is at the pixel), for comparison: it changes with distance (flat, patchy rocks and canopies in the middle distance).");
	ImGui::EndDisabled();
	ImGui::Unindent();
	ImGui::Checkbox("Sharp Contact Base Filter", &settings.SharpContactBaseFilter);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text(
			"On (default): the shadow map's own blur stays narrow (2 texels), so contact shadows stay sharp; the softness then comes from\n"
			"the distance to the blocker. Wide enough that small leaf shadows do not shimmer while you walk. Character shadows keep\n"
			"their own blur. Off: the wider fixed blur of before (up to 8 texels) stays under it.");
	ImGui::Checkbox("RT-Matched Penumbra Width", &settings.RtMatchedPenumbraWidth);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text(
			"On (default): the soft edge is as wide as the ray-traced sun shadow's: the whole sun disc plus Ray Tracing's own blur, up to\n"
			"64 pixels, so the dapple under tall trees is as soft and low-contrast as with Ray Tracing on. Off: the narrower 53b width\n"
			"(Ray Tracing's blur alone, at most 16 pixels at High), for comparison.");
	ImGui::EndDisabled();
	ImGui::Unindent();
	{
		const auto pen = globals::features::rayTracing.GetSunPenumbraParams();
		if (settings.RtMatchedPenumbraWidth)
			ImGui::TextDisabled("Softness: Ray Tracing > Sun Shadows > Shadow Edge Softness (sun size) = %.2f deg; width as Ray Tracing's, up to %.0f px",
				pen.coneDegrees, kSoftRtMatchedCapPx);
		else
			ImGui::TextDisabled("Softness: Ray Tracing > Sun Shadows > Shadow Edge Softness (sun size) = %.2f deg; 53b width, up to %.0f px", pen.coneDegrees,
				pen.maxRadiusPx);
	}
	if (ImGui::TreeNode("Diagnostics##SoftSun")) {
		ImGui::Checkbox("Show Penumbra Radius", &softSunDebugView);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text(
				"Tints every pixel the soft sun shadows blur: blue = a narrow soft edge, through green, to red = the widest (the cap shown in the\n"
				"status line below: 64 px with RT-Matched Penumbra Width; the same colours as Ray Tracing's Penumbra debug view). Untinted = left\n"
				"as it was (contact shadows, open light, deep shadow). Not saved.");
		if (SoftSunRanThisFrame())
			ImGui::Text("Status: ran this frame (%u x %u, sun size %.2f deg, up to %.0f px, %u taps)", softLastWidth, softLastHeight, softLastConeDegrees,
				softLastMaxRadius, softLastTaps);
		else
			ImGui::Text("Status: not run this frame (%s)", softSunSkipReason);
		if (softDiagValid) {
			const int count = std::clamp(static_cast<int>(softDiag[12] + 0.5f), 0, 3);
			std::string line = std::format("Shadow map texel (from the matrices, {:.0f} px):", softDiag[13]);
			std::string contact = "Contact Only contact length (before the seam blend / fade):";
			bool haveContact = false;
			for (int c = 0; c < count; ++c) {
				line += std::format(" cascade {} = {:.2f} units", c, 0.5f * (softDiag[c * 4] + softDiag[c * 4 + 1]));
				float biasUnits = 0.0f, contactLength = 0.0f;
				if (CascadeContactNumbers(c, biasUnits, contactLength)) {  // (53g)
					line += std::format(" (bias {:.1f} units)", biasUnits);
					contact += std::format(" cascade {} = {:.1f} units", c, contactLength);
					haveContact = true;
				}
				if (c + 1 < count)
					line += ",";
			}
			ImGui::TextUnformatted(line.c_str());
			if (haveContact)
				ImGui::TextUnformatted(contact.c_str());
		} else {
			ImGui::TextUnformatted("Shadow map texel: not measured yet");
		}
		if (globals::state && sssContactFrame == globals::state->frameCount)  // (53g)
			ImGui::Text("Screen Space Shadows: Contact Only this frame, decided by %s", sssContactMapCasters ? "shadow-map casters" : "the mask value (53d rule)");
		else
			ImGui::TextUnformatted("Screen Space Shadows: Contact Only not used this frame");
		ImGui::Text("Sharp Contact Base Filter in the mask: %s", SharpContactBaseActive() ? "on" : "off");
		ImGui::TreePop();
	}

	if (ImGui::TreeNode("Advanced")) {
		ImGui::Checkbox("Merge Vanilla God-Ray Shadow Maps", &settings.MergeGodRayMaps);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text(
				"Upstream behaviour: also uses the shadow maps vanilla Volumetric Lighting draws for its\n"
				"light shafts. Only applied while vanilla Volumetric Lighting is running.");
		ImGui::Text("Status: %s", VsmValid() ? "built this frame" : (WantsVsm() ? "not built (no sun shadow here)" : "off"));
		if (sourceWidth)
			ImGui::Text("Sun shadow map: %u px, god-ray maps merged: %s", sourceWidth, usedGodRayMaps ? "yes" : "no");
		ImGui::TreePop();
	}
}

void VolumetricShadows::LoadSettings(json& o_json)
{
	settings = o_json;
}

void VolumetricShadows::SaveSettings(json& o_json)
{
	o_json = settings;
}

void VolumetricShadows::RestoreDefaultSettings()
{
	settings = {};
}
