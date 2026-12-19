#include "ScreenSpaceGI.h"
#include "Features/Upscaling/WorldCamera.h"  // (54o) the one world-camera read

#include <DirectXTex.h>

#include "Deferred.h"
#include "State.h"
#include "Util.h"
#include "Utils/Batch37b.h"
#include "Utils/GpuTimers.h"
#include "Utils/HistoryRegistry.h"  // (stage C, C4)
#include "Utils/ViewHistory.h"  // (stage C, C2)
#include "Features/Upscaling.h"  // (46p) Save GPU Memory switches

namespace
{
	// (46p) The indirect-light textures may be absent (Save GPU Memory, GI off): a null view reads 0 / discards writes.
	template <class T>
	ID3D11ShaderResourceView* SrvOf(const T& a_texture)
	{
		return a_texture ? a_texture->srv.get() : nullptr;
	}
	template <class T>
	ID3D11UnorderedAccessView* UavOf(const T& a_texture)
	{
		return a_texture ? a_texture->uav.get() : nullptr;
	}
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ScreenSpaceGI::Settings,
	Enabled,
	EnableGI,
	EnableExperimentalSpecularGI,
	NumSlices,
	NumSteps,
	ResolutionMode,
	MinScreenRadius,
	AORadius,
	GIRadius,
	Thickness,
	DepthFadeRange,
	GISaturation,
	GIDistanceCompensation,
	AOPower,
	GIStrength,
	EnableTemporalDenoiser,
	EnableBlur,
	DepthDisocclusion,
	NormalDisocclusion,
	MaxAccumFrames,
	MaxAccumFramesAO,
	BlurRadius,
	DistanceNormalisation,
	EnableContactAo,
	ContactRadius,
	ContactStrength)

////////////////////////////////////////////////////////////////////////////////////

void ScreenSpaceGI::RestoreDefaultSettings()
{
	settings = {};
	Batch37b::settings.ssgiAoSparesDirect = false;
	recompileFlag = true;
}

void ScreenSpaceGI::DrawSettings()
{
	static bool showAdvanced;

	if (!ShadersOK())
		ImGui::TextColored({ 1, 0, 0, 1 }, "Compute shaders failed to compile!");

	///////////////////////////////
	ImGui::SeparatorText("Toggles");

	ImGui::Checkbox("Show Advanced Options", &showAdvanced);

	if (ImGui::BeginTable("Toggles", 3)) {
		ImGui::TableNextColumn();
		ImGui::Checkbox("Enabled", &settings.Enabled);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Enable Screen Space Global Illumination. When disabled, all other settings are ignored.");
		}

		ImGui::TableNextColumn();
		{
			auto ilToggleGuard = Util::DisableGuard(!settings.Enabled);
			recompileFlag |= ImGui::Checkbox("Indirect Lighting (IL)", &settings.EnableGI);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("Light bouncing off nearby surfaces, e.g. a red wall tinting the floor red. Off = ambient occlusion only, which is cheaper.");
		}
		ImGui::TableNextColumn();
		if (showAdvanced) {
			recompileFlag |= ImGui::Checkbox("(Experimental) HQ Specular IL", &settings.EnableExperimentalSpecularGI);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("An experimental specular GI that is more accurate but requires more samples. Won't be blurred.");
		}

		ImGui::EndTable();
	}

	ImGui::Checkbox("AO does not darken direct light", &Batch37b::settings.ssgiAoSparesDirect);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(
			"Off (default): SSGI's AO dims the ambient light fully and everything else (sunlight, lamps) by its square root.\n"
			"On: SSGI's AO dims only the ambient light; sunlit corners stay as bright as the sun makes them. With SSRT\n"
			"diffuse on, its traced bounce light is no longer dimmed either (it has its own occlusion).\n"
			"Switching it rebuilds one shader: a brief hitch.");

	///////////////////////////////
	ImGui::SeparatorText("Quality/Performance");

	{
		auto qualityGuard = Util::DisableGuard(!settings.Enabled);

		if (ImGui::BeginTable("Presets", 5)) {
			ImGui::TableNextColumn();
			if (ImGui::Button("AO only", { -1, 0 })) {
				settings.NumSlices = 1;
				settings.NumSteps = 6;
				settings.EnableBlur = true;
				settings.EnableGI = false;
				recompileFlag = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("1 Slice, 6 Steps, blur enabled, no GI\n");

			ImGui::TableNextColumn();
			if (ImGui::Button("Low", { -1, 0 })) {
				settings.NumSlices = 10;
				settings.NumSteps = 12;
				settings.ResolutionMode = 2;
				settings.EnableBlur = true;
				settings.EnableGI = true;
				recompileFlag = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("Quarter res and blurry.");

			ImGui::TableNextColumn();
			if (ImGui::Button("Standard", { -1, 0 })) {
				settings.NumSlices = 4;
				settings.NumSteps = 8;
				settings.ResolutionMode = 1;
				settings.EnableBlur = true;
				settings.EnableGI = true;
				recompileFlag = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("Half res and somewhat stable.");

			ImGui::TableNextColumn();
			if (ImGui::Button("Extreme", { -1, 0 })) {
				settings.NumSlices = 4;
				settings.NumSteps = 8;
				settings.ResolutionMode = 0;
				settings.EnableBlur = true;
				settings.EnableGI = true;
				recompileFlag = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("Full res and clean.");

			ImGui::TableNextColumn();
			if (ImGui::Button("Reference", { -1, 0 })) {
				settings.NumSlices = 8;
				settings.NumSteps = 10;
				settings.ResolutionMode = 0;
				settings.EnableBlur = true;
				settings.EnableGI = true;
				recompileFlag = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("Reference mode.");

			ImGui::EndTable();
		}

		if (showAdvanced) {
			ImGui::SliderInt("Slices", (int*)&settings.NumSlices, 1, 10);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text(
					"How many directions do the samples take.\n"
					"Controls noise.");

			ImGui::SliderInt("Steps Per Slice", (int*)&settings.NumSteps, 1, 20);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text(
					"How many samples does it take in one direction.\n"
					"Controls accuracy of lighting, and noise when effect radius is large.");
		}

		if (ImGui::BeginTable("Less Work", 3)) {
			ImGui::TableNextColumn();
			recompileFlag |= ImGui::RadioButton("Full Res", &settings.ResolutionMode, 0);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("Calculated at full resolution: sharpest and most stable, but the slowest.");
			ImGui::TableNextColumn();
			recompileFlag |= ImGui::RadioButton("Half Res", &settings.ResolutionMode, 1);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("Calculated at half resolution: much faster, slightly softer.");
			ImGui::TableNextColumn();
			recompileFlag |= ImGui::RadioButton("Quarter Res", &settings.ResolutionMode, 2);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("Calculated at quarter resolution: fastest, but blurrier and less stable.");

			ImGui::EndTable();
		}
	}

	///////////////////////////////
	ImGui::SeparatorText("Visual");

	{
		auto visualGuard = Util::DisableGuard(!settings.Enabled);

		ImGui::SliderFloat("AO Power", &settings.AOPower, 0.f, 6.f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("How dark the ambient occlusion (shadowing in corners and creases) is. Higher = darker, 0 = none.");

		{
			auto ilGuard = Util::DisableGuard(!settings.EnableGI);
			ImGui::SliderFloat("IL Source Brightness", &settings.GIStrength, 0.f, 6.f, "%.2f");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				std::vector<std::string> tooltipLines = {
					"How bright the bounced light is. 1.0 is physically correct, but the game's own ambient light already includes some bounce, so values below 1 usually look more balanced."
				};
				Util::DrawMultiLineTooltip(tooltipLines);
			}
		}

		ImGui::Separator();

		ImGui::SliderFloat("AO radius", &settings.AORadius, 10.f, 1024.0f, "%.1f units");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			std::vector<std::string> tooltipLines = {
				"A smaller radius produces tighter AO.",
				Util::Units::FormatDistance(settings.AORadius)
			};
			Util::DrawMultiLineTooltip(tooltipLines);
		}

		{
			auto ilRadiusGuard = Util::DisableGuard(!settings.EnableGI);

			ImGui::SliderFloat("IL radius", &settings.GIRadius, 10.f, 1024.0f, "%.1f units");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				std::vector<std::string> tooltipLines = {
					"A larger radius produces wider IL.",
					Util::Units::FormatDistance(settings.GIRadius)
				};
				Util::DrawMultiLineTooltip(tooltipLines);
			}
		}

		if (showAdvanced) {
			ImGui::SliderFloat("Min Screen Radius", &settings.MinScreenRadius, 0.f, 0.05f, "%.3f");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text(
					"The minimum screen-space effect radius as proportion of display width, to prevent far field AO being too small.");
		}

		ImGui::SliderFloat2("Depth Fade Range", &settings.DepthFadeRange.x, 1e4, 5e4, "%.0f units");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			std::vector<std::string> tooltipLines = {
				"Distance range where depth-based effects fade out.",
				"Near: " + Util::Units::FormatDistance(settings.DepthFadeRange.x),
				"Far: " + Util::Units::FormatDistance(settings.DepthFadeRange.y)
			};
			Util::DrawMultiLineTooltip(tooltipLines);
		}

		if (showAdvanced) {
			ImGui::Separator();

			ImGui::SliderFloat("Thickness", &settings.Thickness, 0.f, 0.5f, "%.3f");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				std::vector<std::string> tooltipLines = {
					"How thick objects are assumed to be when they block light (scales with distance). Higher = fuller, darker shadowing; lower = light slips behind objects more easily.",
					"Affects both AO and indirect light."
				};
				Util::DrawMultiLineTooltip(tooltipLines);
			}
		}
	}

	///////////////////////////////
	ImGui::SeparatorText("Visual - IL");

	{
		auto visualILGuard = Util::DisableGuard(!settings.Enabled || !settings.EnableGI);

		if (showAdvanced) {
			ImGui::SliderFloat("IL Distance Compensation", &settings.GIDistanceCompensation, -5.0f, 5.0f, "%.1f");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("Brighten/Dimming further radiance samples.");

			ImGui::Separator();
		}

		Util::PercentageSlider("IL Saturation", &settings.GISaturation);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("Colour strength of the bounced light. Lower = less colour tinting from nearby surfaces.");
	}

	///////////////////////////////
	ImGui::SeparatorText("Contact AO");

	{
		auto contactGuard = Util::DisableGuard(!settings.Enabled);

		recompileFlag |= ImGui::Checkbox("Enable Contact AO", &settings.EnableContactAo);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			std::vector<std::string> tooltipLines = {
				"Adds tiny contact shadows that the main AO is too coarse to catch: hair against a face, clothing against skin, a window frame against the wall.",
				"Always runs at full resolution, even when SSGI is set to half or quarter. Small cost; off costs nothing."
			};
			Util::DrawMultiLineTooltip(tooltipLines);
		}

		// (P2.4 follow-up) The one place a contact AO problem is allowed to be reported, now that
		// it can no longer masquerade as a whole-feature compile failure. Deliberately after the
		// tooltip block rather than straight after the checkbox: HoverTooltipWrapper tests the
		// *last* submitted item, so a widget between the two would steal the checkbox's tooltip.
		// recompileFlag also has to be clear, so the line does not flash during the one frame
		// between ticking the box and the rebuild that answers it.
		if (settings.EnableContactAo && !contactAoActive && !recompileFlag)
			ImGui::TextColored({ 1, 0.4f, 0.4f, 1 }, "Contact AO shader failed to compile; the rest of SSGI is running.");

		{
			auto contactValueGuard = Util::DisableGuard(!settings.EnableContactAo);

			ImGui::SliderFloat("Contact Radius", &settings.ContactRadius, 2.0f, 60.0f, "%.1f cm", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				std::vector<std::string> tooltipLines = {
					"How far contact shadows reach, in centimetres. 15 cm suits hair and cloth.",
					"Raising it makes them noisier, not better; for wider shadows raise AO radius instead."
				};
				Util::DrawMultiLineTooltip(tooltipLines);
			}

			ImGui::SliderFloat("Contact Strength", &settings.ContactStrength, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				std::vector<std::string> tooltipLines = {
					"How dark contact shadows get. 1.0 is already strong; higher is rarely needed.",
					"0 hides them but still costs performance; use the checkbox above to turn them off."
				};
				Util::DrawMultiLineTooltip(tooltipLines);
			}

			// (49h) Smooth Contact AO: (53b) retired, always on (switch removed, key ignored).
		}
	}

	///////////////////////////////
	ImGui::SeparatorText("Denoising");

	{
		auto denoiseGuard = Util::DisableGuard(!settings.Enabled);

		if (ImGui::BeginTable("denoisers", 2)) {
			ImGui::TableNextColumn();
			recompileFlag |= ImGui::Checkbox("Temporal Denoiser", &settings.EnableTemporalDenoiser);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("Blends the result over several frames to remove grain and flicker. Off = noisy, but no trailing behind moving objects.");

			ImGui::TableNextColumn();
			ImGui::Checkbox("Blur", &settings.EnableBlur);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("Smooths leftover grain in the bounced light (not the AO). Off = sharper but grainier.");

			ImGui::EndTable();
		}

		if (showAdvanced) {
			ImGui::Separator();

			{
				auto temporalGuard = Util::DisableGuard(!settings.EnableTemporalDenoiser);
				ImGui::SliderInt("Max Frame Accumulation", (int*)&settings.MaxAccumFrames, 1, 64, "%d", ImGuiSliderFlags_AlwaysClamp);
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text("How many past frames to accumulate results with. Higher values are less noisy but potentially cause ghosting.");

				ImGui::SliderInt("Max Frame Accumulation (AO)", (int*)&settings.MaxAccumFramesAO, 1, 64, "%d", ImGuiSliderFlags_AlwaysClamp);
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text(
						"Same as above, but for ambient occlusion only. "
						"Higher = less flicker, but moving objects leave a dark trail behind them.");
			}

			ImGui::Separator();

			{
				auto disocclusionGuard = Util::DisableGuard(!settings.EnableTemporalDenoiser && !settings.EnableGI);

				Util::PercentageSlider("Movement Disocclusion", &settings.DepthDisocclusion, 0.f, 20.f);
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text(
						"If a pixel has moved too far from the last frame, its radiance will not be carried to this frame.\n"
						"Lower values are stricter.");

				ImGui::Separator();
			}

			{
				auto blurGuard = Util::DisableGuard(!settings.EnableBlur);
				ImGui::SliderFloat("Blur Radius", &settings.BlurRadius, 0.f, 30.f, "%.1f px");
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text("How wide the blur is. Higher = smoother bounced light, but small details get washed out.");

				if (showAdvanced) {
					ImGui::SliderFloat("Geometry Weight", &settings.DistanceNormalisation, 0.f, 5.f, "%.2f");
					if (auto _tt = Util::HoverTooltipWrapper())
						ImGui::Text(
							"Higher value makes the blur more sensitive to differences in geometry.");
				}
			}
		}
	}

	///////////////////////////////
	ImGui::SeparatorText("Debug");

	if (ImGui::TreeNode("Buffer Viewer")) {
		static float debugRescale = .3f;
		ImGui::SliderFloat("View Resize", &debugRescale, 0.f, 1.f);

		BUFFER_VIEWER_NODE(texNoise, debugRescale)
		BUFFER_VIEWER_NODE(texWorkingDepth, debugRescale)
		BUFFER_VIEWER_NODE(texPrevGeo, debugRescale)
		BUFFER_VIEWER_NODE(texRadiance, debugRescale)
		BUFFER_VIEWER_NODE(texAo[0], debugRescale)
		BUFFER_VIEWER_NODE(texAo[1], debugRescale)
		BUFFER_VIEWER_NODE(texIlY[0], debugRescale)
		BUFFER_VIEWER_NODE(texIlY[1], debugRescale)
		BUFFER_VIEWER_NODE(texIlCoCg[0], debugRescale)
		BUFFER_VIEWER_NODE(texIlCoCg[1], debugRescale)
		BUFFER_VIEWER_NODE(texContactAo[0], debugRescale)
		BUFFER_VIEWER_NODE(texContactAo[1], debugRescale)

		ImGui::TreePop();
	}
}

void ScreenSpaceGI::LoadSettings(json& o_json)
{
	settings = o_json;
	if (o_json.is_object() && o_json.contains("AoSparesDirect") && o_json["AoSparesDirect"].is_boolean())
		Batch37b::settings.ssgiAoSparesDirect = o_json["AoSparesDirect"].get<bool>();

	recompileFlag = true;
}

void ScreenSpaceGI::SaveSettings(json& o_json)
{
	o_json = settings;
	o_json["AoSparesDirect"] = Batch37b::settings.ssgiAoSparesDirect;
}

void ScreenSpaceGI::SetupResources()
{
	auto renderer = globals::game::renderer;
	auto device = globals::d3d::device;

	logger::debug("Creating buffers...");
	{
		ssgiCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<SSGICB>());
	}

	logger::debug("Creating textures...");
	{
		D3D11_TEXTURE2D_DESC texDesc{
			.Width = 64,
			.Height = 64,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = DXGI_FORMAT_R32_UINT,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
			.Format = texDesc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = {
				.MostDetailedMip = 0,
				.MipLevels = texDesc.MipLevels }
		};
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
			.Format = texDesc.Format,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = 0 }
		};

		auto mainTex = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
		mainTex.texture->GetDesc(&texDesc);
		ilMainDesc = texDesc;  // (46p) the indirect-light textures are (re)made from it (CreateIlTextures)
		srvDesc.Format = uavDesc.Format = texDesc.Format = DXGI_FORMAT_R11G11B10_FLOAT;
		texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		texDesc.MipLevels = srvDesc.Texture2D.MipLevels = 5;

		// (46p) Radiance (+ its prefilter copy), IL Y / CoCg and specular GI: made here unless Save GPU Memory leaves them out
		// (GI and specular GI off); CompileComputeShaders makes or drops them as the settings change.
		if (!IlTexturesOmitted()) {
			try {
				CreateIlTextures();
			} catch (const std::exception& e) {
				ReleaseIlTextures();
				ilCreateFailed = true;
				logger::error("[SSGI] (46p) Indirect-light textures could not be created ({}); indirect lighting stays off this session", e.what());
			}
		}

		texDesc.BindFlags &= ~D3D11_BIND_RENDER_TARGET;
		texDesc.MiscFlags &= ~D3D11_RESOURCE_MISC_GENERATE_MIPS;
		texDesc.Format = srvDesc.Format = uavDesc.Format = DXGI_FORMAT_R16_FLOAT;

		{
			texWorkingDepth = eastl::make_unique<Texture2D>(texDesc);
			texWorkingDepth->CreateSRV(srvDesc);
			for (int i = 0; i < 5; ++i) {
				uavDesc.Texture2D.MipSlice = i;
				DX::ThrowIfFailed(device->CreateUnorderedAccessView(texWorkingDepth->resource.get(), &uavDesc, uavWorkingDepth[i].put()));
			}
		}

		uavDesc.Texture2D.MipSlice = 0;
		texDesc.MipLevels = srvDesc.Texture2D.MipLevels = 1;

		srvDesc.Format = uavDesc.Format = texDesc.Format = DXGI_FORMAT_R8_UNORM;
		{
			texAo[0] = eastl::make_unique<Texture2D>(texDesc);
			texAo[0]->CreateSRV(srvDesc);
			texAo[0]->CreateUAV(uavDesc);

			texAo[1] = eastl::make_unique<Texture2D>(texDesc);
			texAo[1]->CreateSRV(srvDesc);
			texAo[1]->CreateUAV(uavDesc);

			texAccumFrames[0] = eastl::make_unique<Texture2D>(texDesc);
			texAccumFrames[0]->CreateSRV(srvDesc);
			texAccumFrames[0]->CreateUAV(uavDesc);

			texAccumFrames[1] = eastl::make_unique<Texture2D>(texDesc);
			texAccumFrames[1]->CreateSRV(srvDesc);
			texAccumFrames[1]->CreateUAV(uavDesc);

			// (contact AO) Full resolution regardless of ResolutionMode -- these are the only SSGI
			// buffers whose *used* extent does not follow it. One byte per texel, so the pair costs
			// about 7 MB at 1440p and 17 MB at 4K. Never cleared: the neighbourhood fence in
			// contactAo.cs.hlsl drags whatever they contain into the current frame's own range
			// before it is used, so there is no uninitialised-history state to defend against.
			texContactAo[0] = eastl::make_unique<Texture2D>(texDesc);
			texContactAo[0]->CreateSRV(srvDesc);
			texContactAo[0]->CreateUAV(uavDesc);

			texContactAo[1] = eastl::make_unique<Texture2D>(texDesc);
			texContactAo[1]->CreateSRV(srvDesc);
			texContactAo[1]->CreateUAV(uavDesc);
		}

		// (47n) Contact AO's own view depth per frame (the uncovered-area test of its history), same extent, R16_FLOAT.
		srvDesc.Format = uavDesc.Format = texDesc.Format = DXGI_FORMAT_R16_FLOAT;
		{
			texContactDepth[0] = eastl::make_unique<Texture2D>(texDesc);
			texContactDepth[0]->CreateSRV(srvDesc);
			texContactDepth[0]->CreateUAV(uavDesc);

			texContactDepth[1] = eastl::make_unique<Texture2D>(texDesc);
			texContactDepth[1]->CreateSRV(srvDesc);
			texContactDepth[1]->CreateUAV(uavDesc);
			contactDepthValid = false;
		}

		srvDesc.Format = uavDesc.Format = texDesc.Format = DXGI_FORMAT_R11G11B10_FLOAT;
		{
			texPrevGeo = eastl::make_unique<Texture2D>(texDesc);
			texPrevGeo->CreateSRV(srvDesc);
			texPrevGeo->CreateUAV(uavDesc);
		}
	}

	logger::debug("Loading noise texture...");
	{
		DirectX::ScratchImage image;
		try {
			std::filesystem::path path{ "Data\\Shaders\\ScreenSpaceGI\\fast_2uges.dds" };

			DX::ThrowIfFailed(LoadFromDDSFile(path.c_str(), DirectX::DDS_FLAGS_NONE, nullptr, image));
		} catch (const DX::com_exception& e) {
			logger::error("{}", e.what());
			return;
		}

		ID3D11Resource* pResource = nullptr;
		try {
			DX::ThrowIfFailed(CreateTexture(device,
				image.GetImages(), image.GetImageCount(),
				image.GetMetadata(), &pResource));
		} catch (const DX::com_exception& e) {
			logger::error("{}", e.what());
			return;
		}

		texNoise = eastl::make_unique<Texture2D>(reinterpret_cast<ID3D11Texture2D*>(pResource));

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
			.Format = texNoise->desc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = {
				.MostDetailedMip = 0,
				.MipLevels = 1 }
		};
		texNoise->CreateSRV(srvDesc);
	}

	logger::debug("Creating samplers...");
	{
		D3D11_SAMPLER_DESC samplerDesc = {
			.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR,
			.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP,
			.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP,
			.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP,
			.MaxAnisotropy = 1,
			.MinLOD = 0,
			.MaxLOD = D3D11_FLOAT32_MAX
		};
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, linearClampSampler.put()));

		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, pointClampSampler.put()));
	}

	CompileComputeShaders();
}

bool ScreenSpaceGI::IlTexturesOmitted() const
{
	// (46p) Save GPU Memory (always, 47m): with Indirect Lighting and specular GI off nothing reads these (radiance only under GI,
	// the IL / specular histories only feed GI outputs; the AO path checks them for finiteness only, and a null SRV reads 0).
	return ilCreateFailed || (!settings.EnableGI && !settings.EnableExperimentalSpecularGI);
}

void ScreenSpaceGI::CreateIlTextures()
{
	auto device = globals::d3d::device;
	if (!device || ilMainDesc.Width == 0)
		return;
	D3D11_TEXTURE2D_DESC texDesc = ilMainDesc;
	texDesc.Format = DXGI_FORMAT_R11G11B10_FLOAT;
	texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	texDesc.MipLevels = 5;
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = { .Format = texDesc.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = { .MostDetailedMip = 0, .MipLevels = 5 } };
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = { .Format = texDesc.Format, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D, .Texture2D = { .MipSlice = 0 } };

	texRadiance = eastl::make_unique<Texture2D>(texDesc);
	texRadiance->CreateSRV(srvDesc);
	texRadiance->CreateUAV(uavDesc);  // Create default UAV for mip 0

	// Create individual UAVs for each mip level for prefiltering
	for (uint i = 0; i < 5; ++i) {
		D3D11_UNORDERED_ACCESS_VIEW_DESC mipUavDesc = {
			.Format = DXGI_FORMAT_R11G11B10_FLOAT,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = i }
		};
		DX::ThrowIfFailed(device->CreateUnorderedAccessView(texRadiance->resource.get(), &mipUavDesc, uavRadiance[i].put()));
	}

	// Create temporary texture for prefiltering (single mip level, used as SRV input)
	D3D11_TEXTURE2D_DESC tempTexDesc = texDesc;
	tempTexDesc.MipLevels = 1;
	tempTexDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
	D3D11_SHADER_RESOURCE_VIEW_DESC tempSrvDesc = { .Format = DXGI_FORMAT_R11G11B10_FLOAT, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 } };
	texRadianceTemp = eastl::make_unique<Texture2D>(tempTexDesc);
	texRadianceTemp->CreateSRV(tempSrvDesc);

	// As SetupResources made them before 46p: one mip, no render target, no mip generation.
	texDesc.BindFlags &= ~D3D11_BIND_RENDER_TARGET;
	texDesc.MiscFlags &= ~D3D11_RESOURCE_MISC_GENERATE_MIPS;
	texDesc.MipLevels = srvDesc.Texture2D.MipLevels = 1;
	srvDesc.Format = uavDesc.Format = texDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
	for (int i = 0; i < 2; ++i) {
		texIlY[i] = eastl::make_unique<Texture2D>(texDesc);
		texIlY[i]->CreateSRV(srvDesc);
		texIlY[i]->CreateUAV(uavDesc);
		texGiSpecular[i] = eastl::make_unique<Texture2D>(texDesc);
		texGiSpecular[i]->CreateSRV(srvDesc);
		texGiSpecular[i]->CreateUAV(uavDesc);
	}
	srvDesc.Format = uavDesc.Format = texDesc.Format = DXGI_FORMAT_R16G16_FLOAT;
	for (int i = 0; i < 2; ++i) {
		texIlCoCg[i] = eastl::make_unique<Texture2D>(texDesc);
		texIlCoCg[i]->CreateSRV(srvDesc);
		texIlCoCg[i]->CreateUAV(uavDesc);
	}
}

void ScreenSpaceGI::ReleaseIlTextures()
{
	texRadiance = nullptr;
	texRadianceTemp = nullptr;
	for (auto& uav : uavRadiance)
		uav = nullptr;
	for (int i = 0; i < 2; ++i) {
		texIlY[i] = nullptr;
		texIlCoCg[i] = nullptr;
		texGiSpecular[i] = nullptr;
	}
}

void ScreenSpaceGI::ClearShaderCache()
{
	static const std::vector<winrt::com_ptr<ID3D11ComputeShader>*> shaderPtrs = {
		&prefilterDepthsCompute, &prefilterRadianceCompute, &radianceDisoccCompute, &giCompute, &blurCompute, &upsampleCompute, &contactAoCompute
	};

	for (auto shader : shaderPtrs)
		*shader = nullptr;

	CompileComputeShaders();
}

std::vector<std::pair<const char*, const char*>> ScreenSpaceGI::CommonDefines(int a_resolutionMode, bool a_temporal, bool a_gi, bool a_specularGI, bool a_contactAo)
{
	// (54o) The permutation defines of one compile round (CompileComputeShaders) and of the game start's precompile of every round.
	std::vector<std::pair<const char*, const char*>> defines;
	if (REL::Module::IsVR())
		defines.push_back({ "VR", "" });
	if (a_resolutionMode == 1)
		defines.push_back({ "HALF_RES", "" });
	if (a_resolutionMode == 2)
		defines.push_back({ "QUARTER_RES", "" });
	if (a_temporal)
		defines.push_back({ "TEMPORAL_DENOISER", "" });
	if (a_gi)
		defines.push_back({ "GI", "" });
	if (a_specularGI)
		defines.push_back({ "GI_SPECULAR", "" });
	// Only upsample.cs.hlsl reads this; contactAo.cs.hlsl derives its own composite gate from
	// the resolution defines instead. Handed to the whole set rather than to one entry because
	// an unreferenced macro changes no bytecode, and singling out one shader here has been the
	// source of more mistakes in this file than it has saved lines.
	if (a_contactAo)
		defines.push_back({ "CONTACT_AO", "" });
	return defines;
}

void ScreenSpaceGI::PrecompileAllVariants()
{
	// (54o) Every compile round the settings can reach (Resolution x Temporal Denoiser x GI x Specular GI x Contact AO), at the game start
	// (the one compile queue): a settings change takes made objects.
	auto path = [](std::string_view a_file) { return (std::filesystem::path("Data\\Shaders\\ScreenSpaceGI") / a_file).wstring(); };
	for (int resolution = 0; resolution <= 2; ++resolution)
		for (const bool temporal : { false, true })
			for (const bool gi : { false, true })
				for (const bool specular : { false, true })
					for (const bool contactAo : { false, true }) {
						const auto common = CommonDefines(resolution, temporal, gi, specular, contactAo);
						// (stage C) contactAo and radianceDisocc also with HR_ONE_RULE (History Reset: One Signal for All Effects on), appended last as
						// CompileComputeShaders does: the switch only takes the other made object.
						auto withOneRule = [](std::vector<std::pair<const char*, const char*>> a_defines) {
							a_defines.push_back({ "HR_ONE_RULE", "" });
							return a_defines;
						};
						if (contactAo)
							Util::PrecompileShaderVariant(path("contactAo.cs.hlsl").c_str(), common, "cs_5_0");
						if (contactAo)
							Util::PrecompileShaderVariant(path("contactAo.cs.hlsl").c_str(), withOneRule(common), "cs_5_0");
						for (std::size_t pass = 0; pass < std::size(kPassFiles); ++pass) {
							std::vector<std::pair<const char*, const char*>> defines;
							if (pass == 0)
								defines.push_back({ "LINEAR_FILTER", "" });
							defines.insert(defines.end(), common.begin(), common.end());
							Util::PrecompileShaderVariant(path(kPassFiles[pass]).c_str(), defines, "cs_5_0");
							if (pass == 2 || pass == 4 || pass == 5)  // radianceDisocc, blur, upsample (stage C: their same-surface weights)
								Util::PrecompileShaderVariant(path(kPassFiles[pass]).c_str(), withOneRule(defines), "cs_5_0");
						}
					}
}

void ScreenSpaceGI::CompileComputeShaders()
{
	// (batch 37b, C-2) What this round compiles GI for. DrawSSGI decides the IL-only skips from
	// this, not from the live setting, so the two can never disagree for a frame.
	compiledWithGI = settings.EnableGI;
	// (46p) Save GPU Memory: the indirect-light textures follow the settings this round compiles for.
	if (IlTexturesOmitted()) {
		if (texRadiance) {
			ReleaseIlTextures();
			logger::info("[SSGI] (46p) Indirect lighting and specular GI off: their textures released");
		}
	} else if (!texRadiance && ilMainDesc.Width != 0) {
		// Mid-frame (DrawSSGI -> recompile): a failure must not leave the render hook; GI then stays off for the session.
		try {
			CreateIlTextures();
			if (auto* context = globals::d3d::context) {
				// A fresh temporal history starts from zero, never from whatever the new memory held.
				const FLOAT zero[4] = { 0.f, 0.f, 0.f, 0.f };
				for (auto* uav : { UavOf(texRadiance), UavOf(texIlY[0]), UavOf(texIlY[1]), UavOf(texIlCoCg[0]), UavOf(texIlCoCg[1]), UavOf(texGiSpecular[0]),
						 UavOf(texGiSpecular[1]) })
					if (uav)
						context->ClearUnorderedAccessViewFloat(uav, zero);
			}
			logger::info("[SSGI] (46p) Indirect-light textures created");
		} catch (const std::exception& e) {
			ReleaseIlTextures();
			ilCreateFailed = true;
			logger::error("[SSGI] (46p) Indirect-light textures could not be created ({}); indirect lighting stays off this session", e.what());
		}
	}

	struct ShaderCompileInfo
	{
		winrt::com_ptr<ID3D11ComputeShader>* programPtr;
		std::string_view filename;
		std::vector<std::pair<const char*, const char*>> defines;
	};

	auto compile = [](std::string_view filename, const std::vector<std::pair<const char*, const char*>>& defines) {
		auto path = std::filesystem::path("Data\\Shaders\\ScreenSpaceGI") / filename;
		return reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(path.c_str(), defines, "cs_5_0"));
	};

	// The permutation defines every pass in one compile round shares. Built by one function so
	// that the round is internally consistent by construction -- in particular on CONTACT_AO,
	// which upsample.cs.hlsl uses to decide whether to read a texture only contactAo.cs.hlsl
	// writes. A round that gave the two different answers would bind an unwritten SRV.
	auto commonDefines = [this](bool contactAo) {
		return CommonDefines(settings.ResolutionMode, settings.EnableTemporalDenoiser, settings.EnableGI, settings.EnableExperimentalSpecularGI, contactAo);
	};

	// (contact AO) Resolved first, and the answer drives the shared define, so contact AO can
	// never cost more than itself.
	//
	// (P2.4 follow-up) The previous shape put contactAoCompute in ShadersOK() instead, which made
	// the pass load-bearing for the entire feature and produced a false "Compute shaders failed to
	// compile!" the moment the setting was switched on: the recompile that would have built the
	// shader was itself gated behind ShadersOK() in DrawSSGI, so turning the checkbox on left
	// SSGI permanently dead with nothing in the log, because nothing had ever been compiled. The
	// availability of one optional pass is now a property this function decides and records,
	// rather than a verdict on the whole feature.
	// (stage C) The one same-surface test and the ViewHistory reset bit (HR_ONE_RULE) while History Reset: One Signal for All Effects is on.
	compiledOneRule = Util::ViewHistory::Enabled();
	auto withOneRule = [this](std::vector<std::pair<const char*, const char*>> a_defines) {
		if (compiledOneRule)
			a_defines.push_back({ "HR_ONE_RULE", "" });
		return a_defines;
	};
	contactAoCompute = nullptr;
	contactAoActive = false;
	if (settings.EnableContactAo) {
		if (auto rawPtr = compile("contactAo.cs.hlsl", withOneRule(commonDefines(true)))) {
			contactAoCompute.attach(rawPtr);
			contactAoActive = true;
		} else {
			logger::error("ScreenSpaceGI: contact AO compute shader failed to compile; running without contact AO. The rest of SSGI is unaffected.");
		}
	}

	const auto defines = commonDefines(contactAoActive);

	std::vector<ShaderCompileInfo>
		shaderInfos = {
			{ &prefilterDepthsCompute, kPassFiles[0], { { "LINEAR_FILTER", "" } } },
			{ &prefilterRadianceCompute, kPassFiles[1], {} },
			{ &radianceDisoccCompute, kPassFiles[2], {} },
			{ &giCompute, kPassFiles[3], {} },
			{ &blurCompute, kPassFiles[4], {} },
			{ &upsampleCompute, kPassFiles[5], {} },
		};

	for (auto& info : shaderInfos) {
		info.defines.insert(info.defines.end(), defines.begin(), defines.end());
		if (info.programPtr == &radianceDisoccCompute || info.programPtr == &blurCompute || info.programPtr == &upsampleCompute)
			info.defines = withOneRule(info.defines);  // (stage C)
		if (auto rawPtr = compile(info.filename, info.defines))
			info.programPtr->attach(rawPtr);
	}

	recompileFlag = false;
}

bool ScreenSpaceGI::ShadersOK()
{
	// (P2.4 follow-up) Deliberately no contact AO term. Contact AO is an optional pass that
	// degrades on its own (see contactAoActive), so a problem confined to it must not read as
	// "SSGI's compute shaders failed to compile" and must not take indirect lighting and ambient
	// occlusion down with it.
	return texNoise && prefilterDepthsCompute && prefilterRadianceCompute && radianceDisoccCompute && giCompute && blurCompute && upsampleCompute;
}

void ScreenSpaceGI::UpdateSB()
{
	// (46p) texWorkingDepth: the same size as texRadiance, and always there (texRadiance is not with Save GPU Memory, GI off).
	float2 res = { (float)texWorkingDepth->desc.Width, (float)texWorkingDepth->desc.Height };
	float2 dynres = Util::ConvertToDynamic(res);
	dynres = { floor(dynres.x), floor(dynres.y) };

	static float4x4 prevInvView[2] = {};

	SSGICB data;
	{
		for (int eyeIndex = 0; eyeIndex < (1 + REL::Module::IsVR()); ++eyeIndex) {
			// (54o, contract "世界相机单一来源") The world camera and its last-frame view from the one entry; off: the shadow state's view data and
			// this pass's own last-frame copy, as before.
			const auto worldCamera = UpscalingCamera::GetWorldCamera(static_cast<std::uint32_t>(eyeIndex));
			const auto& eye = worldCamera.viewData;

			data.PrevInvViewMat[eyeIndex] = worldCamera.singleSource ? (worldCamera.previousValid ? float4x4(worldCamera.previousViewInverse) : float4x4(eye.viewMat.Invert())) : prevInvView[eyeIndex];
			data.NDCToViewMul[eyeIndex] = { 2.0f / eye.projMat(0, 0), -2.0f / eye.projMat(1, 1) };
			data.NDCToViewAdd[eyeIndex] = { -1.0f / eye.projMat(0, 0), 1.0f / eye.projMat(1, 1) };
			if (REL::Module::IsVR())
				data.NDCToViewMul[eyeIndex].x *= 2;

			if (!worldCamera.singleSource)
				prevInvView[eyeIndex] = eye.viewMat.Invert();
		}

		data.TexDim = res;
		data.RcpTexDim = float2(1.0f) / res;
		data.FrameDim = dynres;
		data.RcpFrameDim = float2(1.0f) / dynres;
		data.FrameIndex = globals::state->frameCount;

		data.NumSlices = settings.NumSlices;
		data.NumSteps = settings.NumSteps;
		data.MinScreenRadius = settings.MinScreenRadius * dynres.x;

		data.EffectRadius = std::max(settings.AORadius, settings.GIRadius);
		data.AORadius = settings.AORadius / data.EffectRadius;
		data.GIRadius = settings.GIRadius / data.EffectRadius;
		data.Thickness = settings.Thickness;
		data.DepthFadeRange = settings.DepthFadeRange;
		data.DepthFadeScaleConst = 1 / (settings.DepthFadeRange.y - settings.DepthFadeRange.x);

		data.GISaturation = settings.GISaturation;
		data.GIDistanceCompensation = settings.GIDistanceCompensation;
		data.GICompensationMaxDist = settings.AORadius;

		data.AOPower = settings.AOPower;
		data.GIStrength = settings.GIStrength;

		data.DepthDisocclusion = settings.DepthDisocclusion;
		// (stage C) A ViewHistory screen reset (cut, teleport, load, POV, map, render size) with the shaders built for it (HR_ONE_RULE: History
		// Reset: One Signal for All Effects on): ContactFlags bit 3, radianceDisocc and contactAo take no history this frame.
		ssgiHistoryResetThisFrame = compiledOneRule && Util::ViewHistory::Enabled() && Util::ViewHistory::Reset(Util::ViewHistory::Consumer::kScreen);
		data.NormalDisocclusion = settings.NormalDisocclusion;
		data.MaxAccumFrames = settings.MaxAccumFrames;
		data.MaxAccumFramesAO = settings.MaxAccumFramesAO;
		data.BlurRadius = settings.BlurRadius;
		data.DistanceNormalisation = settings.DistanceNormalisation;

		data.ContactRadius = settings.ContactRadius;
		data.ContactStrength = settings.ContactStrength;

		// (S4.13) The render extent the history textures were written at. prevFrameDim starts
		// at zero, so the first frame after a load publishes 0 -- which the consumers treat as
		// "no usable history extent" and fall back to this frame's, exactly the behaviour they
		// had before. Every subsequent frame carries the real value.
		data.PrevFrameDim = (prevFrameDim.x > 0.0f && prevFrameDim.y > 0.0f) ? prevFrameDim : dynres;
		// (47n) Contact AO: bit 0 the uncovered-area test + 4-frame window, bit 1 last frame's contact depth is there to test against.
		data.ContactFlags = 1u | (contactDepthValid ? 2u : 0u) | 4u;  // (48o) ContactGhostFix always on; (49h) bit 2 Smooth Contact AO, (53b) always on
		if (ssgiHistoryResetThisFrame)
			data.ContactFlags |= 8u;  // (stage C) kSSGIFlagHistoryReset (ScreenSpaceGI/common.hlsli)
		data.ssgiPad0 = 0.0f;
	}

	ssgiCB->Update(data);

	// (S4.13) Recorded after the buffer is published, so it describes the frame whose passes
	// are about to run -- i.e. the frame whose output the *next* frame will read as history.
	prevFrameDim = dynres;
}

void ScreenSpaceGI::DrawSSGI()
{
	auto context = globals::d3d::context;

	auto imageSpaceManager = RE::ImageSpaceManager::GetSingleton();
	GET_INSTANCE_MEMBER(BSImagespaceShaderISSAOBlurH, imageSpaceManager);

	// Disable vanilla SSAO
	bool* enableSSAO = reinterpret_cast<bool*>(reinterpret_cast<uintptr_t>(BSImagespaceShaderISSAOBlurH.get()) + 0x50LL);
	*enableSSAO = false;

	// (P2.4 follow-up) The pending recompile is consumed *before* anything can gate on
	// ShadersOK(), and this ordering is load-bearing rather than tidiness.
	//
	// recompileFlag is set by the settings that change the shader permutation, and some of those
	// settings invalidate ShadersOK() by definition -- switching a pass on means the shader for it
	// does not exist yet. Consuming the flag after the guard below therefore deadlocked: the guard
	// returned, the recompile never ran, ShadersOK() stayed false, and the feature reported a
	// compile failure for a permutation it had never attempted. Recovery required a restart or the
	// global shader-cache button. Nothing about the flag's meaning depends on the feature being
	// enabled or on the current shaders being good, so it is honoured unconditionally; the flag is
	// cleared inside the recompile, so a genuine compile failure cannot spin here.
	// (46p) Save GPU Memory switched: the indirect-light textures follow on the recompile.
	if (ilMainDesc.Width != 0 && IlTexturesOmitted() == (texRadiance != nullptr))
		recompileFlag = true;
	// (stage C) History Reset: One Signal for All Effects switched: radianceDisocc and contactAo switch to the build with / without HR_ONE_RULE
	// (both made at the game start by PrecompileAllVariants: the round takes made objects, nothing compiles on a visible frame).
	if (compiledOneRule != Util::ViewHistory::Enabled())
		recompileFlag = true;
	if (recompileFlag)
		ClearShaderCache();

	// (46f) Ray Tracing's RTAO override is per frame: set again (after this function) only when its composite runs.
	aoOverride = nullptr;
	ranThisFrame = false;
	contactAoThisFrame = nullptr;

	if (!(settings.Enabled && ShadersOK())) {
		ilPassesSkipped = false;
		FLOAT clr[4] = { 0.f, 0.f, 0.f, 0.f };
		context->ClearUnorderedAccessViewFloat(texAo[outputAoIdx]->uav.get(), clr);
		if (texIlY[outputIlIdx] && texIlCoCg[outputIlIdx]) {  // (46p) absent with Save GPU Memory (GI off)
			context->ClearUnorderedAccessViewFloat(UavOf(texIlY[outputIlIdx]), clr);
			context->ClearUnorderedAccessViewFloat(UavOf(texIlCoCg[outputIlIdx]), clr);
		}
		return;
	}

	ZoneScoped;
	TracyD3D11Zone(globals::state->tracyCtx, "SSGI");

	static uint lastFrameAoTexIdx = 0;
	static uint lastFrameGITexIdx = 0;
	static uint lastFrameAccumTexIdx = 0;
	uint inputAoTexIdx = lastFrameAoTexIdx;
	uint inputGITexIdx = lastFrameGITexIdx;

	// (batch 37b, C-2) IL off: the radiance copy + prefilter and the IL blur serve nothing.
	// (46p) Or the indirect-light textures are absent (could not be made): nothing to prefilter or blur.
	const bool skipIlPasses = !compiledWithGI || !texRadiance;
	ilPassesSkipped = skipIlPasses;

	//////////////////////////////////////////////////////

	UpdateSB();

	//////////////////////////////////////////////////////

	auto renderer = globals::game::renderer;
	auto rts = renderer->GetRuntimeData().renderTargets;
	auto deferred = globals::deferred;

	float2 size = Util::ConvertToDynamic(globals::state->screenSize);
	auto resolution = std::array{ (uint)size.x, (uint)size.y };
	auto resChoices = std::array{
		resolution, std::array{ resolution[0] >> 1, resolution[1] >> 1 }, std::array{ resolution[0] >> 2, resolution[1] >> 2 }
	};
	auto internalRes = resChoices[settings.ResolutionMode];

	std::array<ID3D11ShaderResourceView*, 11> srvs = { nullptr };
	std::array<ID3D11UnorderedAccessView*, 6> uavs = { nullptr };
	std::array<ID3D11SamplerState*, 2> samplers = { pointClampSampler.get(), linearClampSampler.get() };
	auto cb = ssgiCB->CB();

	auto resetViews = [&]() {
		srvs.fill(nullptr);
		uavs.fill(nullptr);

		context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
		context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
	};

	//////////////////////////////////////////////////////

	context->CSSetConstantBuffers(1, 1, &cb);
	context->CSSetSamplers(0, (uint)samplers.size(), samplers.data());

	Util::GpuPassTimers::GetSingleton()->Begin(Util::GpuBucket::SSGI);

	// prefilter depths
	{
		TracyD3D11Zone(globals::state->tracyCtx, "SSGI - Prefilter Depths");

		srvs.at(0) = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY].depthSRV;
		for (int i = 0; i < 5; ++i)
			uavs.at(i) = uavWorkingDepth[i].get();

		context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
		context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
		context->CSSetShader(prefilterDepthsCompute.get(), nullptr, 0);
		context->Dispatch((resolution[0] + 15) >> 4, (resolution[1] + 15) >> 4, 1);
	}

	// fetch radiance and disocclusion
	{
		TracyD3D11Zone(globals::state->tracyCtx, "SSGI - Radiance Disocc");

		resetViews();
		srvs.at(0) = rts[deferred->forwardRenderTargets[0]].SRV;
		srvs.at(1) = texWorkingDepth->srv.get();
		srvs.at(2) = rts[NORMALROUGHNESS].SRV;
		srvs.at(3) = texPrevGeo->srv.get();
		srvs.at(4) = rts[RE::RENDER_TARGET::kMOTION_VECTOR].SRV;
		srvs.at(5) = texAccumFrames[lastFrameAccumTexIdx]->srv.get();
		srvs.at(6) = texAo[inputAoTexIdx]->srv.get();
		srvs.at(7) = SrvOf(texIlY[inputGITexIdx]);
		srvs.at(8) = SrvOf(texIlCoCg[inputGITexIdx]);
		srvs.at(9) = SrvOf(texGiSpecular[inputAoTexIdx]);
		srvs.at(10) = nullptr;

		uavs.at(0) = UavOf(texRadiance);
		uavs.at(1) = texAccumFrames[!lastFrameAccumTexIdx]->uav.get();
		uavs.at(2) = texAo[!inputAoTexIdx]->uav.get();
		uavs.at(3) = UavOf(texIlY[!inputGITexIdx]);
		uavs.at(4) = UavOf(texIlCoCg[!inputGITexIdx]);
		uavs.at(5) = UavOf(texGiSpecular[!inputAoTexIdx]);

		context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
		context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
		context->CSSetShader(radianceDisoccCompute.get(), nullptr, 0);
		context->Dispatch((internalRes[0] + 7u) >> 3, (internalRes[1] + 7u) >> 3, 1);
		// (stage C, C4) History registry: SSGI and its contact AO ran; on a ViewHistory reset they dropped their history.
		Util::HistoryRegistry::NoteRan(Util::HistoryRegistry::Row::kSsgi, ssgiHistoryResetThisFrame);

		// Prefilter radiance texture instead of using GenerateMips for proper dynamic resolution handling
		//
		// (batch 37b, C-2) Only gi.cs.hlsl reads texRadiance, and only inside #ifdef GI (the
		// IL sampling loop). With Indirect Lighting off nothing ever reads it, so the copy and
		// the 5-level prefilter are pure waste; skipping them cannot change any other output.
		if (!skipIlPasses) {
			TracyD3D11Zone(globals::state->tracyCtx, "SSGI - Prefilter Radiance");

			// First copy mip 0 from radiance to temporary texture to avoid read/write conflict
			context->CopySubresourceRegion(
				texRadianceTemp->resource.get(), 0, 0, 0, 0,
				texRadiance->resource.get(), 0, nullptr);

			resetViews();
			srvs.at(0) = SrvOf(texRadianceTemp);  // Use temporary texture as input
			uavs.at(0) = uavRadiance[0].get();        // Mip 0
			uavs.at(1) = uavRadiance[1].get();        // Mip 1
			uavs.at(2) = uavRadiance[2].get();        // Mip 2
			uavs.at(3) = uavRadiance[3].get();        // Mip 3
			uavs.at(4) = uavRadiance[4].get();        // Mip 4

			context->CSSetShaderResources(0, 1, srvs.data());
			context->CSSetUnorderedAccessViews(0, 5, uavs.data(), nullptr);
			context->CSSetShader(prefilterRadianceCompute.get(), nullptr, 0);
			context->Dispatch((internalRes[0] + 15u) >> 4, (internalRes[1] + 15u) >> 4, 1);
		}

		inputAoTexIdx = !inputAoTexIdx;
		inputGITexIdx = !inputGITexIdx;
		lastFrameAccumTexIdx = !lastFrameAccumTexIdx;
	}

	// GI
	{
		TracyD3D11Zone(globals::state->tracyCtx, "SSGI - GI");

		resetViews();
		srvs.at(0) = texWorkingDepth->srv.get();
		srvs.at(1) = rts[NORMALROUGHNESS].SRV;
		srvs.at(2) = SrvOf(texRadiance);
		srvs.at(3) = texNoise->srv.get();
		srvs.at(4) = texAccumFrames[lastFrameAccumTexIdx]->srv.get();
		srvs.at(5) = texAo[inputAoTexIdx]->srv.get();
		srvs.at(6) = SrvOf(texIlY[inputGITexIdx]);
		srvs.at(7) = SrvOf(texIlCoCg[inputGITexIdx]);
		srvs.at(8) = SrvOf(texGiSpecular[inputAoTexIdx]);

		uavs.at(0) = texAo[!inputAoTexIdx]->uav.get();
		uavs.at(1) = UavOf(texIlY[!inputGITexIdx]);
		uavs.at(2) = UavOf(texIlCoCg[!inputGITexIdx]);
		uavs.at(3) = UavOf(texGiSpecular[!inputAoTexIdx]);
		uavs.at(4) = texPrevGeo->uav.get();

		context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
		context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
		context->CSSetShader(giCompute.get(), nullptr, 0);
		context->Dispatch((internalRes[0] + 7u) >> 3, (internalRes[1] + 7u) >> 3, 1);

		inputAoTexIdx = !inputAoTexIdx;
		inputGITexIdx = !inputGITexIdx;
		lastFrameGITexIdx = inputGITexIdx;
		lastFrameAoTexIdx = inputAoTexIdx;
	}

	// blur
	//
	// (batch 37b, C-2) The blur only filters IL (outIlY / outIlCoCg); AO passes it untouched.
	// Its one other store is accumFrames, an exact R8 copy of the same texel (blur.cs.hlsl), and
	// the flip below makes the next frame read that copy. Skipping the pass and the flip makes the
	// next frame read the original instead: identical bytes everywhere the copy would have
	// written, and every reader of the accumulation buffer (radianceDisocc's history taps,
	// gi.cs.hlsl, blur.cs.hlsl) only reads texels the copy covers or the current frame's
	// radianceDisocc wrote. With IL off the IL buffers carry gi.cs.hlsl's decaying-to-zero
	// history, which the AO path never reads (only their finiteness, which the blur preserves).
	// So AO and contact AO stay bit-identical.
	if (settings.EnableBlur && !skipIlPasses) {
		TracyD3D11Zone(globals::state->tracyCtx, "SSGI - Diffuse Blur");

		resetViews();
		srvs.at(0) = texWorkingDepth->srv.get();
		srvs.at(1) = rts[NORMALROUGHNESS].SRV;
		srvs.at(2) = texAccumFrames[lastFrameAccumTexIdx]->srv.get();
		srvs.at(3) = SrvOf(texIlY[inputGITexIdx]);
		srvs.at(4) = SrvOf(texIlCoCg[inputGITexIdx]);

		uavs.at(0) = texAccumFrames[!lastFrameAccumTexIdx]->uav.get();
		uavs.at(1) = UavOf(texIlY[!inputGITexIdx]);
		uavs.at(2) = UavOf(texIlCoCg[!inputGITexIdx]);

		context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
		context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
		context->CSSetShader(blurCompute.get(), nullptr, 0);
		context->Dispatch((internalRes[0] + 7u) >> 3, (internalRes[1] + 7u) >> 3, 1);

		inputGITexIdx = !inputGITexIdx;
		lastFrameGITexIdx = inputGITexIdx;
		lastFrameAccumTexIdx = !lastFrameAccumTexIdx;
	}

	Util::GpuPassTimers::GetSingleton()->End(Util::GpuBucket::SSGI);

	// contact AO
	//
	// Placed after the GI/blur chain and before the upsample, because in half and quarter res the
	// upsample is the pass that folds this term into the AO channel and therefore has to be able to
	// read the result. Runs at the full render extent in every resolution mode.
	//
	// Note which AO buffer this must NOT write: texAo[inputAoTexIdx] is the pure GI occlusion the
	// GI pass just produced, and radianceDisocc.cs.hlsl reads it as *history* next frame
	// (lastFrameAoTexIdx). Folding contact occlusion into it would feed the term back through
	// SSGI's own temporal chain and compound it once per frame. Full-resolution mode therefore
	// composites into the other slot of the pair, which is free at this point in the frame, and
	// leaves inputAoTexIdx alone.
	static uint lastFrameContactIdx = 0;
	uint contactIdx = lastFrameContactIdx;
	uint aoOutIdx = inputAoTexIdx;

	// (P2.4 follow-up) contactAoActive, not settings.EnableContactAo: the setting says what the
	// user asked for, this says what the current compile round actually produced, and it is what
	// upsample.cs.hlsl was given CONTACT_AO for. The two can only differ when the shader failed to
	// compile, and in that case the pass must be skipped rather than dispatched with a null shader.
	if (contactAoActive) {
		TracyD3D11Zone(globals::state->tracyCtx, "SSGI - Contact AO");
		Util::GpuPassTimers::GetSingleton()->Begin(Util::GpuBucket::SSGIContactAO);

		resetViews();
		srvs.at(0) = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY].depthSRV;
		srvs.at(1) = rts[NORMALROUGHNESS].SRV;
		srvs.at(2) = rts[RE::RENDER_TARGET::kMOTION_VECTOR].SRV;
		srvs.at(3) = texContactAo[contactIdx]->srv.get();
		srvs.at(5) = SrvOf(texContactDepth[contactIdx]);  // (47n) last frame's contact depth

		uavs.at(0) = texContactAo[!contactIdx]->uav.get();
		uavs.at(2) = UavOf(texContactDepth[!contactIdx]);  // (47n) this frame's, for the next

		if (settings.ResolutionMode == 0) {
			srvs.at(4) = texAo[inputAoTexIdx]->srv.get();
			uavs.at(1) = texAo[!inputAoTexIdx]->uav.get();
			aoOutIdx = !inputAoTexIdx;
		}

		context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
		context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
		context->CSSetShader(contactAoCompute.get(), nullptr, 0);
		Util::HistoryRegistry::NoteRan(Util::HistoryRegistry::Row::kSsgiContactAo, ssgiHistoryResetThisFrame);  // (stage C) its accumulation, reset by the flag
		context->Dispatch((resolution[0] + 7u) >> 3, (resolution[1] + 7u) >> 3, 1);

		contactIdx = !contactIdx;
		lastFrameContactIdx = contactIdx;
		contactDepthValid = texContactDepth[0] && texContactDepth[1];  // (47n) written every dispatch
	} else {
		contactDepthValid = false;
	}
	// (47w) After the if/else: 47n moved this into the else branch, so with contact AO on the interval was never closed. GPU timer
	// intervals do not nest, so every later timed pass of the frame lost its row (and its CsPasses scope stayed pushed) until the
	// next frame closed it: inflated overlay numbers. End with no open interval is a no-op, so the skipped path is safe too.
	Util::GpuPassTimers::GetSingleton()->End(Util::GpuBucket::SSGIContactAO);

	// upsample
	if (settings.ResolutionMode != 0) {
		Util::GpuPassTimers::GetSingleton()->Begin(Util::GpuBucket::SSGI);
		resetViews();
		srvs.at(0) = texWorkingDepth->srv.get();
		srvs.at(1) = texAo[inputAoTexIdx]->srv.get();
		srvs.at(2) = SrvOf(texIlY[inputGITexIdx]);
		srvs.at(3) = SrvOf(texIlCoCg[inputGITexIdx]);
		srvs.at(4) = SrvOf(texGiSpecular[inputAoTexIdx]);
		if (contactAoActive)
			srvs.at(5) = texContactAo[contactIdx]->srv.get();

		uavs.at(0) = texAo[!inputAoTexIdx]->uav.get();
		uavs.at(1) = UavOf(texIlY[!inputGITexIdx]);
		uavs.at(2) = UavOf(texIlCoCg[!inputGITexIdx]);
		uavs.at(3) = UavOf(texGiSpecular[!inputAoTexIdx]);

		context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
		context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
		context->CSSetShader(upsampleCompute.get(), nullptr, 0);
		context->Dispatch((resolution[0] + 7u) >> 3, (resolution[1] + 7u) >> 3, 1);

		inputAoTexIdx = !inputAoTexIdx;
		inputGITexIdx = !inputGITexIdx;
		aoOutIdx = inputAoTexIdx;

		Util::GpuPassTimers::GetSingleton()->End(Util::GpuBucket::SSGI);
	}

	outputAoIdx = aoOutIdx;
	outputIlIdx = inputGITexIdx;
	outputSpecularIdx = inputAoTexIdx;
	// (46f) For Ray Tracing's RTAO composite (RTAO keeps the contact AO).
	ranThisFrame = true;
	contactAoThisFrame = contactAoActive ? texContactAo[contactIdx]->srv.get() : nullptr;

	// cleanup
	resetViews();

	samplers.fill(nullptr);
	cb = nullptr;

	context->CSSetConstantBuffers(1, 1, &cb);
	context->CSSetSamplers(0, (uint)samplers.size(), samplers.data());
	context->CSSetShader(nullptr, nullptr, 0);
}