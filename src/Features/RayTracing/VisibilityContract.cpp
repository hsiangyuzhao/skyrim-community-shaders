// (S4, specs/spec-s4.md 2.9, tools\screfrender\s4-definitions.md amendment 9) The visibility contract's C++ side: the launch latch of
// "Visibility Rules", Light Limit Fix's strict-flag bits, the D1 forward records (t54 / t58) and their translation (ContractForwardCS), the
// Diagnostics view and the status line. Everything here is inert in the Old build (the default): ContractStrictBits returns 0 and nothing
// is created or bound.

#include "Features/RayTracing.h"

#include "State.h"
#include "Utils/D3D.h"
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
}

bool RayTracing::VisibilityContractCompiled() const
{
	std::call_once(vcOnce, [this]() {
		vcCompiled = settings.VisibilityRules == 1u;
		logger::info("[RayTracing] Visibility Rules for this session: {} ({})", vcCompiled ? "New" : "Old",
			vcCompiled ? "Lighting is compiled with VISIBILITY_CONTRACT" : "the legacy Lighting, no contract resources");
	});
	return vcCompiled;
}

std::uint32_t RayTracing::ContractStrictBits()
{
	if (!loaded || !VisibilityContractCompiled() || !globals::state)
		return 0u;
	std::uint32_t bits = kStrictFlagContract | (std::min(vcDebugView, kViewCount - 1u) << kStrictDebugShift);
	const std::uint32_t frame = globals::state->frameCount;
	// The records describe this frame's hair layer: translated once it is bound, again whenever t56 / t41 are rebound this frame.
	if (hairBound && hairBoundFrame == frame) {
		if (vcTranslatedFrame != frame || vcTranslatedGeneration != vcInputGeneration)
			TranslateContract();
		if (vcBound && vcTranslatedFrame == frame && vcTranslatedTag == hairBoundTag)
			bits |= kStrictFlagRecValid;
	}
	return bits;
}

bool RayTracing::TranslateContract()
{
	auto* context = globals::d3d::context;
	const std::uint32_t frame = globals::state->frameCount;
	vcTranslatedFrame = frame;
	vcTranslatedGeneration = vcInputGeneration;
	vcTranslatedTag = hairBoundTag;
	ID3D11ShaderResourceView* hair = backend.HairLayerSRV();
	if (!hair || vcForwardFailed) {
		vcStatus = vcForwardFailed ? "NOT RUNNING: ContractForwardCS did not compile (see CommunityShaders.log); hair and transmission answers fall back to the screen" :
		                             "waiting: no hair layer this frame";
		return false;
	}
	// The record textures at the hair layer's size (the render size).
	std::uint32_t width = 0, height = 0;
	{
		winrt::com_ptr<ID3D11Resource> resource;
		hair->GetResource(resource.put());
		if (auto texture = resource.try_as<ID3D11Texture2D>()) {
			D3D11_TEXTURE2D_DESC d{};
			texture->GetDesc(&d);
			width = d.Width;
			height = d.Height;
		}
	}
	if (width == 0 || height == 0)
		return false;
	if (!vcRecordA.texture || vcRecordWidth != width || vcRecordHeight != height) {
		UnbindContract();
		vcRecordA = {};
		vcRecordB = {};
		if (!CreateRecordTexture(vcRecordA.texture, vcRecordA.srv, vcRecordA.uav, width, height, "RayTracing ContractRecordA") ||
			!CreateRecordTexture(vcRecordB.texture, vcRecordB.srv, vcRecordB.uav, width, height, "RayTracing ContractRecordB")) {
			vcRecordA = {};
			vcRecordB = {};
			vcRecordWidth = vcRecordHeight = 0;
			vcStatus = std::format("NOT RUNNING: the forward records ({}x{} R16G16B16A16_UINT) could not be created", width, height);
			logger::warn("[RayTracing] Visibility contract: {}", vcStatus);
			return false;
		}
		vcRecordWidth = width;
		vcRecordHeight = height;
		logger::info("[RayTracing] Visibility contract: forward records A / B (t54 / t58) created at {}x{}", width, height);
	}
	if (!vcForwardCS) {
		vcForwardCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\RayTracing\\ContractForwardCS.hlsl", {}, "cs_5_0")));
		if (!vcForwardCS) {
			vcForwardFailed = true;
			logger::warn("[RayTracing] Visibility contract: ContractForwardCS did not compile; no forward records");
			return false;
		}
	}
	if (!vcForwardCB)
		vcForwardCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<ContractForwardConstants>());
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
	const bool compiled = VisibilityContractCompiled();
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
		ImGui::Text("  the rest is darkened). The rest show one lighting term, the albedo or the normal.");
	}
	if (!compiled)
		ImGui::TextWrapped("Status: off (Visibility Rules was Old at launch).");
}
