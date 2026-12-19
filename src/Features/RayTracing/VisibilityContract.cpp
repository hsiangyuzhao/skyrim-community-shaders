// (S4, specs/spec-s4.md 2.9, tools\screfrender\s4-definitions.md amendment 9) The visibility contract's C++ side: the launch latch of
// "Visibility Rules", Light Limit Fix's strict-flag bits, the D1 forward records (t54 / t58) and their translation (ContractForwardCS), the
// Diagnostics view and the status line. Everything here is inert in the Old build (the default): ContractStrictBits returns 0 and nothing
// is created or bound.

#include "Features/RayTracing.h"
#include "Utils/RuntimeCompile.h"  // (54o) the one compile counter

#include "ContractSize.h"  // (54i) the prewarm's size
#include "Features/LightLimitFix.h"
#include "Features/Upscaling.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"
#include "Utils/GpuTimers.h"
#include "Utils/UI.h"

namespace
{
	constexpr std::uint32_t kStrictFlagContract = 1u << 5;    // VisibilityContract.hlsli kStrictFlagContract
	constexpr std::uint32_t kStrictDebugShift = 6u;           // bits 6 - 9: the Diagnostics view
	constexpr std::uint32_t kStrictFlagRecValid = 1u << 15;  // forward records valid this frame (tag in bits 24 - 31)
	constexpr std::uint32_t kViewCount = 13u;                // views 0 - 12 (VisibilityContract.hlsli DebugOut)

	struct ContractForwardConstants
	{
		std::uint32_t size[4];
	};
	static_assert(sizeof(ContractForwardConstants) % 16 == 0);

	bool CreateRecordTexture(winrt::com_ptr<ID3D11Texture2D>& o_texture, winrt::com_ptr<ID3D11ShaderResourceView>& o_srv,
		winrt::com_ptr<ID3D11UnorderedAccessView>& o_uav, std::uint32_t a_width, std::uint32_t a_height, const char* a_name)
	{
		D3D11_TEXTURE2D_DESC d{};
		d.Width = std::max(a_width, 1u);
		d.Height = std::max(a_height, 1u);
		d.MipLevels = 1;
		d.ArraySize = 1;
		d.Format = DXGI_FORMAT_R16G16B16A16_UINT;
		d.SampleDesc = { 1, 0 };
		d.Usage = D3D11_USAGE_DEFAULT;
		d.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
		auto* device = globals::d3d::device;
		if (FAILED(device->CreateTexture2D(&d, nullptr, o_texture.put())) || FAILED(device->CreateShaderResourceView(o_texture.get(), nullptr, o_srv.put())) ||
			FAILED(device->CreateUnorderedAccessView(o_texture.get(), nullptr, o_uav.put())))
			return false;
		Util::SetResourceName(o_texture.get(), a_name);
		return true;
	}

	RayTracingContractSize::Size TextureSize(ID3D11ShaderResourceView* a_view)
	{
		if (!a_view)
			return {};
		winrt::com_ptr<ID3D11Resource> resource;
		a_view->GetResource(resource.put());
		const auto texture = resource.try_as<ID3D11Texture2D>();
		if (!texture)
			return {};
		D3D11_TEXTURE2D_DESC d{};
		texture->GetDesc(&d);
		return { d.Width, d.Height };
	}
}

bool RayTracing::VisibilityContractCompiled() const
{
	// Latched at the first LoadSettings: a feature-override file applied after it changes only the saved value, not this session's build (review N4).
	std::call_once(vcOnce, [this]() {
		vcCompiled = settings.VisibilityRules == 1u;
		logger::info("[RayTracing] Visibility Rules for this session: {} ({})", vcCompiled ? "New" : "Old",
			vcCompiled ? "Lighting is compiled with VISIBILITY_CONTRACT when Light Limit Fix is loaded" : "the legacy Lighting, no contract resources");
	});
	return vcCompiled;
}

bool RayTracing::ContractInBuild() const
{
	// (S4 review S3) The one predicate: ShaderCache's define, Light Limit Fix's t57, the strict bits, the prewarm, the status line and F7 vc_arm.
	return loaded && globals::features::lightLimitFix.loaded && VisibilityContractCompiled();
}

bool RayTracing::ContractFault() const
{
	return !vcFault.empty();
}

bool RayTracing::EnsureContractShader()
{
	if (ContractFault())
		return false;
	if (!vcForwardCS) {
		NoteFirstUse("ContractForwardCS (visibility contract)", true);
		vcForwardCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\RayTracing\\ContractForwardCS.hlsl", {}, "cs_5_0")));
		if (!vcForwardCS) {
			vcFault = "ContractForwardCS did not compile (see CommunityShaders.log)";
			logger::warn("[RayTracing] Visibility contract: {}; Lighting keeps the old arm this session", vcFault);
			return false;
		}
	}
	if (!vcForwardCB)
		vcForwardCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<ContractForwardConstants>());
	return true;
}

bool RayTracing::EnsureContractResources(std::uint32_t a_width, std::uint32_t a_height)
{
	// (S4 review S2 / S4) Made by the prewarm (main menu, every loading screen) at the render size. Outside it (a resize in play, a cleared
	// shader cache) the same code runs and is counted (F7 prewarm_miss_visible / _menu). A failure latches the legacy arm for the session.
	if (!EnsureContractShader())
		return false;
	const std::uint32_t width = std::max(a_width, 1u), height = std::max(a_height, 1u);
	if (!vcRecordA.texture || vcRecordWidth != width || vcRecordHeight != height) {
		NoteFirstUse("the visibility contract's forward records", true);
		const auto when = prewarmActive ? Util::RuntimeCompile::When::kPrewarm : Util::RuntimeCompile::ClassifyNow(false);  // (54o) the one counter's classes
		const std::string old = vcRecordA.texture ? std::format("{}x{}", vcRecordWidth, vcRecordHeight) : std::string("none");
		// (54i) Not in the prewarm: it runs on the main thread while the loading-screen thread owns the immediate context. The old records stay
		// bound (the context holds them) until the next UnbindPointLights / translation; Lighting reads them only with kStrictFlagRecValid,
		// which a translation of the same frame sets.
		if (!prewarmActive)
			UnbindContract();
		vcRecordA = {};
		vcRecordB = {};
		vcRecordWidth = vcRecordHeight = 0;
		vcTranslatedFrame = UINT32_MAX;  // (54i) the new ones hold no translation yet
		if (!CreateRecordTexture(vcRecordA.texture, vcRecordA.srv, vcRecordA.uav, width, height, "RayTracing ContractRecordA") ||
			!CreateRecordTexture(vcRecordB.texture, vcRecordB.srv, vcRecordB.uav, width, height, "RayTracing ContractRecordB")) {
			vcRecordA = {};
			vcRecordB = {};
			vcFault = std::format("the forward records ({}x{} R16G16B16A16_UINT) could not be created", width, height);
			logger::warn("[RayTracing] Visibility contract: {}; Lighting keeps the old arm this session", vcFault);
			return false;
		}
		vcRecordWidth = width;
		vcRecordHeight = height;
		// (54i) Every one, with the old size and when: a size that goes back and forth shows here.
		logger::info("[RayTracing] Visibility contract: forward records A / B (t54 / t58) made: {} -> {}x{}, {}", old, width, height,
			when == Util::RuntimeCompile::When::kVisible ? "on a VISIBLE frame (F11 open counts)" :
			when == Util::RuntimeCompile::When::kPrewarm ? "by the prewarm (not visible)" :
													  "behind a loading screen or at the main menu (not visible)");
	}
	return true;
}

void RayTracing::PrewarmContract(std::uint32_t& io_m, std::uint32_t& io_n)
{
	// (S4 review S2) Two prewarm keys when the contract is in the build: ContractForwardCS and the records at the render size (the hair
	// layer's size: RunFrame's width / height). May run on the main thread behind a loading screen: no immediate-context call here.
	if (!ContractInBuild() || !globals::state)
		return;
	// (54i) The size the translation will use (ContractSize.h), not ConvertToDynamic: that is the output size behind a loading screen. Before the
	// upscaler's first frame the size is not known: only the shader is made and the records count as not ready.
	namespace S = RayTracingContractSize;
	const float2 screen = globals::state->screenSize;
	const auto& upscaling = globals::features::upscaling;
	S::Size render;
	if (!upscaling.loaded) {
		const float2 size = Util::ConvertToDynamic(screen, true);
		render = S::FromScale(size.x, size.y, 1.0f, 1.0f);
	} else if (upscaling.renderAllocW != 0) {  // (46q) set with the scale
		render = S::FromScale(screen.x, screen.y, upscaling.resolutionScale.x, upscaling.resolutionScale.y);
	}
	const S::Size wanted = S::Wanted(TextureSize(backend.HairLayerSRV()), render);
	if (wanted.Valid())
		EnsureContractResources(wanted.width, wanted.height);
	else {
		EnsureContractShader();
		logger::info("[RayTracing] Visibility contract: the render size is not known yet; the forward records are made at the next loading screen");
	}
	io_m += 2;
	io_n += (vcForwardCS ? 1u : 0u) + (S::Ready(vcRecordA.texture != nullptr, { vcRecordWidth, vcRecordHeight }, wanted) ? 1u : 0u);
}

std::uint32_t RayTracing::ContractStrictBits()
{
	if (!ContractInBuild() || !globals::state)
		return 0u;
	const std::uint32_t frame = globals::state->frameCount;
	// The records describe this frame's hair layer: translated once it is bound, again whenever t56 / t41 are rebound this frame.
	if (hairBound && hairBoundFrame == frame && (vcTranslatedFrame != frame || vcTranslatedGeneration != vcInputGeneration))
		TranslateContract();
	if (ContractFault())
		return 0u;  // (S4 review S4) no translation possible this session: the legacy arm, as the Old build
	std::uint32_t bits = kStrictFlagContract | (std::min(vcDebugView, kViewCount - 1u) << kStrictDebugShift);
	if (hairBound && hairBoundFrame == frame && vcBound && vcTranslatedFrame == frame && vcTranslatedTag == hairBoundTag)
		bits |= kStrictFlagRecValid;
	return bits;
}

bool RayTracing::TranslateContract()
{
	auto* context = globals::d3d::context;
	const std::uint32_t frame = globals::state->frameCount;
	ID3D11ShaderResourceView* hair = backend.HairLayerSRV();
	if (!hair) {
		vcStatus = "waiting: no hair layer this frame";
		return false;
	}
	// The record textures at the hair layer's size (the render size; made by the prewarm, PrewarmContract).
	const auto [width, height] = TextureSize(hair);
	if (width == 0 || height == 0 || !EnsureContractResources(width, height))
		return false;
	ContractForwardConstants cb{ { width, height, 0u, 0u } };
	vcForwardCB->Update(cb);
	// t41 exactly as Lighting reads it now (the legacy reader matches the light's source against these ids).
	ID3D11ShaderResourceView* ids = nullptr;
	context->PSGetShaderResources(41, 1, &ids);

	auto* timers = Util::GpuPassTimers::GetSingleton();
	timers->Begin(Util::GpuBucket::RayTracingContractTranslate);  // F7 vc_translate_ms
	ID3D11Buffer* cbs[1] = { vcForwardCB->CB() };
	ID3D11ShaderResourceView* srvs[2] = { hair, ids };
	ID3D11UnorderedAccessView* uavs[2] = { vcRecordA.uav.get(), vcRecordB.uav.get() };
	context->CSSetConstantBuffers(0, 1, cbs);
	context->CSSetShaderResources(0, 2, srvs);
	context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
	context->CSSetShader(vcForwardCS.get(), nullptr, 0);
	context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
	ID3D11ShaderResourceView* nullSrvs[2]{};
	ID3D11UnorderedAccessView* nullUavs[2]{};
	ID3D11Buffer* nullCbs[1]{};
	context->CSSetShaderResources(0, 2, nullSrvs);
	context->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);
	context->CSSetConstantBuffers(0, 1, nullCbs);
	context->CSSetShader(nullptr, nullptr, 0);
	timers->End(Util::GpuBucket::RayTracingContractTranslate);
	if (ids)
		ids->Release();

	// Binding the records as UAVs unbound them from the pixel shaders: bind them (again) for Lighting.
	ID3D11ShaderResourceView* recA = vcRecordA.srv.get();
	ID3D11ShaderResourceView* recB = vcRecordB.srv.get();
	context->PSSetShaderResources(54, 1, &recA);
	context->PSSetShaderResources(58, 1, &recB);
	vcBound = true;
	vcTranslatedFrame = frame;  // (S4 review N5) only after a translation that bound the records
	vcTranslatedGeneration = vcInputGeneration;
	vcTranslatedTag = hairBoundTag;
	vcRecordsFrame = frame;
	vcStatus = std::format("running: new arm, records translated from the hair layer ({}x{})", width, height);
	return true;
}

void RayTracing::UnbindContract()
{
	if (!vcBound)
		return;
	ID3D11ShaderResourceView* nulls[1]{};
	globals::d3d::context->PSSetShaderResources(54, 1, nulls);
	globals::d3d::context->PSSetShaderResources(58, 1, nulls);
	vcBound = false;
}

void RayTracing::DrawVisibilityContractView()
{
	static constexpr const char* kViews[kViewCount] = { "Off", "Estimator", "Unanswered Lights", "Record Coverage", "Mirror (New vs Old)", "Direct Diffuse",
		"Direct Specular", "Sun Direct", "Point Direct", "Ambient", "Emission", "Albedo", "Normal" };
	// (S4 review N7) A deferred pixel's view goes out through psout.Diffuse: the composite still adds ambient / IBL / SSGI to it.
	const bool compiled = ContractInBuild();
	ImGui::BeginDisabled(!compiled);
	int view = static_cast<int>(std::min(vcDebugView, kViewCount - 1u));
	if (ImGui::Combo("Visibility Contract View", &view, kViews, static_cast<int>(kViewCount)))
		vcDebugView = static_cast<std::uint32_t>(view);
	ImGui::EndDisabled();
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("Not saved; Off by default. Only with Visibility Rules = New (this session). Shows what the new visibility rules decide, in");
		ImGui::Text("  place of the picture (set it, then close the menu to walk around):");
		ImGui::Text("  Estimator: which answer each lit pixel's lamp shadows came from (colour per source). Unanswered Lights: how many lamps got no");
		ImGui::Text("  answer. Record Coverage: which pixels have a hair record. Mirror: magenta where the new rules and the old ones disagree (none expected;");
		ImGui::Text("  the rest is darkened). The rest show one lighting term, the albedo or the normal. On surfaces lit after the opaque pass");
		ImGui::Text("  (deferred), the screen still adds ambient, image-based light and SSGI on top of the shown term.");
	}
	if (!compiled)
		ImGui::TextWrapped("Status: off (Visibility Rules was Old at launch, or Light Limit Fix is not loaded).");
}
