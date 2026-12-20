#include "ScreenSpaceShadows.h"
#include "Features/Upscaling/WorldCamera.h"  // (54o) the one world-camera read

#include "Deferred.h"
#include "Features/RayTracing.h"
#include "Features/TerrainBlending.h"
#include "Features/VolumetricShadows.h"
#include "State.h"
#include "Utils/GpuTimers.h"
#include "Utils/ViewHistory.h"  // (stage C)
#include "Utils/OcclusionOwners.h"  // (A1 item 5)

#pragma warning(push)
#pragma warning(disable: 4838 4244)
#include "ScreenSpaceShadows/bend_sss_cpu.h"
#pragma warning(pop)

using RE::RENDER_TARGETS;

namespace
{
	bool g_maskCompileFailed = false;  // (45k) the RT_CASTER_MASK variant did not compile: not retried every frame
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ScreenSpaceShadows::BendSettings,
	Enable,
	SampleCount,
	SurfaceThickness,
	BilinearThreshold,
	ShadowContrast,  // (47q) WorldSpaceThickness / MinThickness / ContactLength: gone (their keys are ignored and dropped on the next save)
	EnableSoftShadows,  // (52e)
	SoftShadowScale)

void ScreenSpaceShadows::DrawSettings()
{
	if (ImGui::TreeNodeEx("General", ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::Checkbox("Enable", (bool*)&bendSettings.Enable);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("Adds small, sharp sun shadows (contact shadows) that normal shadow maps miss, e.g. under feet and in crevices.");
		ImGui::SliderInt("Sample Count Multiplier", (int*)&bendSettings.SampleCount, 1, 4);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("How far each pixel searches for a shadow caster. Higher = longer contact shadows but slower.");
		ImGui::SliderFloat("Surface Thickness", &bendSettings.SurfaceThickness, 0.005f, 0.05f);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("How thick objects are assumed to be when casting these shadows. Higher = fuller shadows, but thin objects may cast too much.");
		ImGui::SliderFloat("Bilinear Threshold", &bendSettings.BilinearThreshold, 0.02f, 1.0f);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("How big a depth jump counts as an object edge, where depth is not smoothed. Tweak if shadow edges look jagged or leak.");
		ImGui::SliderFloat("Shadow Contrast", &bendSettings.ShadowContrast, 0.0f, 4.0f);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("Sharpens the fade into and out of shadow. Higher = harder, darker contact shadows.");
		// (47q) World-Space Thickness (+ Min Thickness, Contact Length) removed.

		// (52e) Soft Shadows, as Screen Space Point Light Shadows has them: sharp where the caster touches, softer the farther it is.
		ImGui::Checkbox("Enable Soft Shadows", (bool*)&bendSettings.EnableSoftShadows);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text(
				"On (default): these shadows get a soft edge that widens with the distance between the shadow and the object casting it,\n"
				"like real sun shadows - still sharp where the object touches the ground, blurred a hand's width away from it. Close to the\n"
				"softness of the normal (shadow map) sun shadows, so the contact shadows no longer show up as razor-sharp lines that appear\n"
				"and vanish as the view turns. Off: the sharp 51x / 52d look.");
		ImGui::BeginDisabled(!bendSettings.EnableSoftShadows);
		ImGui::SliderFloat("Soft Shadow Scale", &bendSettings.SoftShadowScale, 0.0f, 20.0f, "%.1f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text(
				"How soft: the size of the sun disc that makes the soft edge, in multiples of the real sun (1 = physically sharp, 6 = default,\n"
				"about as soft as the shadow map shadows for casters 1-2 m away). The blur is capped at 8 pixels either side. 0 = sharp.");
		ImGui::EndDisabled();

		ImGui::Spacing();
		ImGui::Spacing();
		ImGui::TreePop();
	}
}

void ScreenSpaceShadows::ReleaseRaymarchShaders()
{
	if (raymarchCS) {
		raymarchCS->Release();
		raymarchCS = nullptr;
	}
	if (raymarchRightCS) {
		raymarchRightCS->Release();
		raymarchRightCS = nullptr;
	}
	if (raymarchMaskCS) {
		raymarchMaskCS->Release();
		raymarchMaskCS = nullptr;
	}
	g_maskCompileFailed = false;
	if (raymarchContactCS) {  // (53b) compiled with the same SAMPLE_COUNT
		raymarchContactCS->Release();
		raymarchContactCS = nullptr;
	}
	contactCompileFailed = false;
}

void ScreenSpaceShadows::ClearShaderCache()
{
	ReleaseRaymarchShaders();
	if (edgeSmoothCS) {
		edgeSmoothCS->Release();
		edgeSmoothCS = nullptr;
	}
	contactCompileFailed = false;
}

ID3D11ComputeShader* ScreenSpaceShadows::GetComputeRaymarchContact()
{
	// (53b) Contact Only: the ray march with SSS_CONTACT_ONLY (every occluder limited to the contact range). Compiled on first use,
	// with the render-size SAMPLE_COUNT (CompileRaymarchShaders releases it when that changes); not retried after a failure.
	CompileRaymarchShaders();
	if (!raymarchContactCS && !contactCompileFailed) {
		const auto sampleCount = std::format("{}", lastCompiledSampleCount);
		std::vector<std::pair<const char*, const char*>> defines{ { "SAMPLE_COUNT", sampleCount.c_str() }, { "SSS_CONTACT_ONLY", "" } };
		if (globals::features::terrainBlending.loaded)
			defines.push_back({ "TERRAIN_BLENDING", "" });
		raymarchContactCS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\ScreenSpaceShadows\\RaymarchCS.hlsl", defines, "cs_5_0");
		contactCompileFailed = raymarchContactCS == nullptr;
	}
	return raymarchContactCS;
}

ID3D11ComputeShader* ScreenSpaceShadows::GetComputeEdgeSmooth()
{
	// (stage C) The HR_ONE_RULE build (the one same-surface test) while History Reset: One Signal for All Effects is on; both builds are made at
	// the game start (PrecompileAllVariants), so a switch change only takes the other made object.
	const bool oneRule = Util::ViewHistory::Enabled();
	if (edgeSmoothCS && edgeSmoothOneRule != oneRule) {
		edgeSmoothCS->Release();
		edgeSmoothCS = nullptr;
	}
	if (!edgeSmoothCS) {
		std::vector<std::pair<const char*, const char*>> defines;
		if (globals::features::terrainBlending.loaded)
			defines.push_back({ "TERRAIN_BLENDING", "" });
		if (oneRule)
			defines.push_back({ "HR_ONE_RULE", "" });
		edgeSmoothOneRule = oneRule;
		edgeSmoothCS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\ScreenSpaceShadows\\EdgeSmoothCS.hlsl", defines, "cs_5_0");
	}
	return edgeSmoothCS;
}

uint ScreenSpaceShadows::GetScaledSampleCount()
{
	// (45 SSS, upstream c021f3e1d) Scale from the render (dynamic) size, not the output size. Before,
	// the shader was compiled for the output size (240 samples at 4K) and cut back at run time to the
	// render-size count (160 at 2560x1440) with a loop break -- same picture, more registers.
	const float2 renderSize = Util::ConvertToDynamic(globals::state->screenSize);

	// Scale sample count based on both dimensions relative to 1920x1080 reference
	float2 referenceRes = { 1920.0f, 1080.0f };
	float referenceArea = referenceRes.x * referenceRes.y;
	float currentArea = renderSize.x * renderSize.y;
	float areaScale = std::sqrt(currentArea / referenceArea);
	uint scaledSampleCount = static_cast<uint>(std::round(std::clamp(bendSettings.SampleCount, 1u, 4u) * 60 * areaScale));

	// Quantize to steps of 8 so small dynamic-resolution changes do not recompile the shader.
	scaledSampleCount = ((scaledSampleCount + 7u) / 8u) * 8u;
	return std::max(scaledSampleCount, 8u);
}

void ScreenSpaceShadows::CompileRaymarchShaders()
{
	const uint scaledSampleCount = GetScaledSampleCount();
	if (scaledSampleCount != lastCompiledSampleCount) {
		lastCompiledSampleCount = scaledSampleCount;
		ReleaseRaymarchShaders();
	}

	if (raymarchCS && (raymarchRightCS || !globals::game::isVR) && (raymarchMaskCS || g_maskCompileFailed || !deferredThisFrame))
		return;

	const auto sampleCount = std::format("{}", scaledSampleCount);
	std::vector<std::pair<const char*, const char*>> defines{ { "SAMPLE_COUNT", sampleCount.c_str() } };
	// (45 SSS, upstream) TerrainBlending swaps its R32_FLOAT blended depth into kPOST_ZPREPASS_COPY;
	// the shader must then declare the depth as float, not unorm.
	if (globals::features::terrainBlending.loaded)
		defines.push_back({ "TERRAIN_BLENDING", "" });

	if (!raymarchCS)
		raymarchCS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\ScreenSpaceShadows\\RaymarchCS.hlsl", defines, "cs_5_0");

	// (45k) Ray Tracing "non-RT casters only": compiled on first use only.
	if (deferredThisFrame && !raymarchMaskCS && !globals::game::isVR) {
		auto maskDefines = defines;
		maskDefines.push_back({ "RT_CASTER_MASK", "" });
		raymarchMaskCS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\ScreenSpaceShadows\\RaymarchCS.hlsl", maskDefines, "cs_5_0");
		g_maskCompileFailed = raymarchMaskCS == nullptr;
	}

	if (globals::game::isVR && !raymarchRightCS) {
		defines.push_back({ "RIGHT", "" });
		raymarchRightCS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\ScreenSpaceShadows\\RaymarchCS.hlsl", defines, "cs_5_0");
	}
}

ID3D11ComputeShader* ScreenSpaceShadows::GetComputeRaymarch()
{
	CompileRaymarchShaders();
	return raymarchCS;
}

ID3D11ComputeShader* ScreenSpaceShadows::GetComputeRaymarchRight()
{
	CompileRaymarchShaders();
	return raymarchRightCS;
}

void ScreenSpaceShadows::DrawShadows(ID3D11ShaderResourceView* a_rtMask, ID3D11ShaderResourceView* a_rtTiles)
{
	ZoneScoped;
	auto state = globals::state;
	TracyD3D11Zone(state->tracyCtx, "Screen Space Shadows");

	auto renderer = globals::game::renderer;
	auto context = globals::d3d::context;

	auto accumulator = *globals::game::currentAccumulator.get();
	auto dirLight = skyrim_cast<RE::NiDirectionalLight*>(accumulator->GetRuntimeData().activeShadowSceneNode->GetRuntimeData().sunLight->light.get());

	auto& directionNi = dirLight->GetWorldDirection();
	float3 light = { directionNi.x, directionNi.y, directionNi.z };
	light.Normalize();
	float4 lightProjection = float4(-light.x, -light.y, -light.z, 0.0f);

	// Helper lambda to calculate light projection for a given eye
	auto CalculateLightProjection = [&](uint32_t eyeIndex = 0) -> std::array<float, 4> {
		auto viewProjMat = UpscalingCamera::GetWorldCamera().frameBuffer->GetCameraViewProj(eyeIndex).Transpose();
		auto projectedLight = DirectX::SimpleMath::Vector4::Transform(lightProjection, viewProjMat);
		return { projectedLight.x, projectedLight.y, projectedLight.z, projectedLight.w };
	};

	auto lightProjectionF = CalculateLightProjection(0);

	float2 renderSize = Util::ConvertToDynamic(state->screenSize);
	int viewportSize[2] = { (int)renderSize.x, (int)renderSize.y };

	if (globals::game::isVR)
		viewportSize[0] /= 2;

	int minRenderBounds[2] = { 0, 0 };
	int maxRenderBounds[2] = { viewportSize[0], viewportSize[1] };

	// Setup common render state
	auto depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
	context->CSSetShaderResources(0, 1, &depth.depthSRV);
	// (45k) Ray Tracing "non-RT casters only": its caster mask at t1 and the RT_CASTER_MASK variant.
	ID3D11ComputeShader* maskShader = nullptr;
	if (a_rtMask && !globals::game::isVR) {
		CompileRaymarchShaders();
		maskShader = raymarchMaskCS;
		if (maskShader) {
			context->CSSetShaderResources(1, 1, &a_rtMask);
			if (a_rtTiles)  // (47r) the per-tile summary of the mask (RtTileMask)
				context->CSSetShaderResources(2, 1, &a_rtTiles);
		}
	}
	rtMaskLastFrame = maskShader != nullptr;  // (54n F) status line only

	// (45 SSS) With Edge Smoothing the ray march writes into rawShadowsTexture and the smoothing pass
	// writes the final texture; otherwise the ray march writes the final texture directly.
	ID3D11ComputeShader* smoothShader = (bendSettings.EdgeSmoothing && rawShadowsTexture && !globals::game::isVR) ? GetComputeEdgeSmooth() : nullptr;
	if (smoothShader) {
		float white[4] = { 1, 1, 1, 1 };
		context->ClearUnorderedAccessViewFloat(rawShadowsTexture->uav.get(), white);
	}

	// (53b) Volumetric Shadows > Soft Sun Shadows by Blocker Distance > Screen Space Shadows: Contact Only. While Ray Tracing does not
	// merge the sun (no caster mask here) and the soft pass wrote this frame's mask: occluders beyond Ray Tracing's contact range cast
	// nothing (SSS_CONTACT_ONLY). (53d) The result multiplies the mask as always (the normal smoothing, no min(): a small contact shadow
	// inside tree shade darkens it). (53g) Which occluders are cut: those the shadow map holds (below), beyond the length that map loses;
	// the 53d gate by the mask value (cut only inside its shadow) remains as the fallback.
	// Needs the smoothing pass; otherwise (or if the variant does not compile) the normal ray march as before.
	// (53g) Decided by shadow-map casters ("Decide by Shadow-Map Casters", default on): t1 the engine's sun cascades and t2 the mask draw's
	// constants, both of this frame (else the 53d gate by the mask value); t3 the mask (the gate's input, bound either way). RtTileMask
	// carries the two bits of this variant (bend_sss_gpu.hlsli kSssContactMapCasters / kSssContactSharpBase).
	ID3D11ComputeShader* contactShader = nullptr;
	uint contactBits = 0;
	auto& shadowMask = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kSHADOW_MASK];
	auto& volumetricShadows = globals::features::volumetricShadows;
	if (!a_rtMask && smoothShader && shadowMask.SRV && volumetricShadows.SssContactOnlyThisFrame())
		contactShader = GetComputeRaymarchContact();
	contactOnlyLastFrame = contactShader != nullptr;
	if (contactShader) {
		auto* deferred = globals::deferred;
		const bool mapCasters = volumetricShadows.SssMapCastersWanted() && deferred->engineShadowMap && deferred->engineShadowFrame == state->frameCount &&
		                        deferred->perShadow && deferred->perShadow->srv;
		ID3D11ShaderResourceView* contactSrvs[3] = { mapCasters ? deferred->engineShadowMap.get() : nullptr, mapCasters ? deferred->perShadow->srv.get() : nullptr,
			shadowMask.SRV };
		context->CSSetShaderResources(1, 3, contactSrvs);
		contactBits = (mapCasters ? 1u : 0u) | (volumetricShadows.SharpContactBaseActive() ? 2u : 0u);
		volumetricShadows.ReportSssContact(mapCasters);
	}

	// (52e) Soft Shadows: the ray march records each shadowed pixel's penumbra radius (u1), the smoothing pass blurs by it (t2). Needs the
	// smoothing pass; the shaders see Soft Shadows off otherwise.
	const bool soft = smoothShader && SoftShadowsActive() && EnsurePenumbraTexture();
	if (soft) {
		float zero[4] = { 0, 0, 0, 0 };
		context->ClearUnorderedAccessViewFloat(penumbraTexture->uav.get(), zero);
	}

	ID3D11UnorderedAccessView* marchUavs[2] = { smoothShader ? rawShadowsTexture->uav.get() : screenSpaceShadowsTexture->uav.get(),
		soft ? penumbraTexture->uav.get() : nullptr };
	context->CSSetUnorderedAccessViews(0, 2, marchUavs, nullptr);

	context->CSSetSamplers(0, 1, &pointBorderSampler);

	auto buffer = raymarchCB->CB();
	context->CSSetConstantBuffers(1, 1, &buffer);

	auto viewport = globals::game::graphicsState;

	float2 dynamicRes = { viewport->GetRuntimeData().dynamicResolutionWidthRatio, viewport->GetRuntimeData().dynamicResolutionHeightRatio };

	// Data shared by every dispatch (and by the edge smoothing pass)
	RaymarchCB common{};
	common.FarDepthValue = 1.0f;
	common.NearDepthValue = 0.0f;
	common.DynamicRes = dynamicRes;
	common.InvDepthTextureSize[0] = 1.0f / (float)viewportSize[0];
	common.InvDepthTextureSize[1] = 1.0f / (float)viewportSize[1];
	common.settings = bendSettings;
	common.settings.SampleCount = std::clamp(bendSettings.SampleCount, 1u, 4u);
	common.settings.RtTileMask = (maskShader && a_rtTiles) ? 1u : 0u;  // (47r)
	common.settings.EnableSoftShadows = soft ? 1u : 0u;                // (52e)
	common.settings.SoftShadowScale = std::clamp(bendSettings.SoftShadowScale, 0.0f, 20.0f);
	if (contactShader) {
		// (53b) Contact Only: the contact range of Ray Tracing's "non-RT casters only" (RT Caster Contact Length x its ray start offset).
		const auto pen = globals::features::rayTracing.GetSunPenumbraParams();
		common.settings.RtTileMask = contactBits;  // (53g) this variant's bits (no caster tiles here)
		common.settings.RtContactScale = pen.contactScale;
		common.settings.RtBiasConstant = pen.biasConstant;
		common.settings.RtBiasPerUnit = pen.biasPerUnit;
		// (A1 item 5) "Contact Only: Follow Skip Ray-Traced Casters" (with Skip Ray-Traced Casters on): the 54n rule is that a screen-space
		// contact shadow covers only what the answering system loses, with no RT slider (RT casters got contact 0 because the ray answers
		// them). Contact Only runs on frames Ray Tracing does not merge the sun, where the cascades answer those casters; so its contact
		// length becomes exactly what the shadow map loses (bend_sss_gpu SssContactLength: 0.5 x scale x L with scale 2 = L) with the
		// ray-start gap as the floor (scale x bias / 2 = bias), and the 53d fallback the ray-start gap itself (2 x (b / 2 + p z / 2)).
		// RT Caster Contact Length (user 4: 2 x the map's loss, floor 8 units) is then not read anywhere, as its greyed slider says.
		// Off: 53g-54n (RT Caster Contact Length).
		if (OcclusionOwners::settings.ContactOnlyFollowsSkip && globals::features::rayTracing.loaded && globals::features::rayTracing.settings.SssSkipRtCasters) {
			common.settings.RtContactScale = 2.0f;
			common.settings.RtBiasConstant = 0.5f * pen.biasConstant;
			common.settings.RtBiasPerUnit = 0.5f * pen.biasPerUnit;
			contactFollowsSkipFrame = globals::state->frameCount;
		}
	}
	{
		// (45 SSS) Linear depth, the sun in view space and the projection scale: Edge Smoothing and (45k) the RT_CASTER_MASK contact range.
		const float4 cameraData = Util::GetCameraData();
		common.CameraData[0] = cameraData.x;
		common.CameraData[1] = cameraData.y;
		common.CameraData[2] = cameraData.z;
		common.CameraData[3] = cameraData.w;

		auto viewMat = UpscalingCamera::GetWorldCamera().frameBuffer->GetCameraView(0).Transpose();
		auto sunVS = DirectX::SimpleMath::Vector4::Transform(lightProjection, viewMat);
		float3 sunDirVS = { sunVS.x, sunVS.y, sunVS.z };
		sunDirVS.Normalize();
		common.SunDirVS[0] = sunDirVS.x;
		common.SunDirVS[1] = sunDirVS.y;
		common.SunDirVS[2] = sunDirVS.z;
		common.SunDirVS[3] = 0.0f;

		const auto& proj = UpscalingCamera::GetWorldCamera().frameBuffer->GetCameraProj(0);
		common.ProjInfo[0] = proj._11 != 0.0f ? 1.0f / proj._11 : 1.0f;
		common.ProjInfo[1] = proj._22 != 0.0f ? 1.0f / proj._22 : 1.0f;
		common.ProjInfo[2] = (float)viewportSize[0];
		common.ProjInfo[3] = (float)viewportSize[1];
	}

	// Shared dispatch logic for both VR and non-VR
	auto DispatchEye = [&](const char* eyeName, ID3D11ComputeShader* shader, const float* lightProj,
						   float invTexSizeX, float invTexSizeY) {
		std::string eventName;
		const char* tracyName = "SSS - Ray March";

		if (globals::state->FrameAnnotationsOn() && eyeName) {
			eventName = std::format("SSS - Ray March ({})", eyeName);
			tracyName = eventName.c_str();
			globals::state->BeginPerfEvent(eventName);
		} else if (globals::state->FrameAnnotationsOn()) {
			globals::state->BeginPerfEvent("SSS - Ray March");
		}

		context->CSSetShader(shader, nullptr, 0);

		auto dispatchList = Bend::BuildDispatchList(const_cast<float*>(lightProj), viewportSize, minRenderBounds, maxRenderBounds);

		for (int i = 0; i < dispatchList.DispatchCount; i++) {
			TracyD3D11Zone(globals::state->tracyCtx, tracyName);

			auto dispatchData = dispatchList.Dispatch[i];

			RaymarchCB data = common;
			data.LightCoordinate[0] = dispatchList.LightCoordinate_Shader[0];
			data.LightCoordinate[1] = dispatchList.LightCoordinate_Shader[1];
			data.LightCoordinate[2] = dispatchList.LightCoordinate_Shader[2];
			data.LightCoordinate[3] = dispatchList.LightCoordinate_Shader[3];

			data.WaveOffset[0] = dispatchData.WaveOffset_Shader[0];
			data.WaveOffset[1] = dispatchData.WaveOffset_Shader[1];

			data.InvDepthTextureSize[0] = invTexSizeX;
			data.InvDepthTextureSize[1] = invTexSizeY;

			raymarchCB->Update(data);

			context->Dispatch(dispatchData.WaveCount[0], dispatchData.WaveCount[1], dispatchData.WaveCount[2]);
		}

		if (globals::state->FrameAnnotationsOn()) {
			globals::state->EndPerfEvent();
		}
	};

	float InvTexSizeX = 1.0f / (float)viewportSize[0];
	float InvTexSizeY = 1.0f / (float)viewportSize[1];

	if (!globals::game::isVR) {
		DispatchEye(nullptr, maskShader ? maskShader : (contactShader ? contactShader : GetComputeRaymarch()), lightProjectionF.data(), InvTexSizeX, InvTexSizeY);
	} else {
		DispatchEye("Left Eye", GetComputeRaymarch(), lightProjectionF.data(), InvTexSizeX, InvTexSizeY);

		// Calculate light projection for right eye
		auto lightProjectionRightF = CalculateLightProjection(1);
		DispatchEye("Right Eye", GetComputeRaymarchRight(), lightProjectionRightF.data(), InvTexSizeX, InvTexSizeY);
	}

	ID3D11UnorderedAccessView* uavs[2]{ nullptr, nullptr };
	context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);  // (52e) u1 too

	if (smoothShader) {
		// (45 SSS) Edge Smoothing: 3x3 depth-aware blur, this frame's ray march only (no history).
		TracyD3D11Zone(globals::state->tracyCtx, "SSS - Edge Smoothing");
		if (globals::state->FrameAnnotationsOn())
			globals::state->BeginPerfEvent("SSS - Edge Smoothing");

		raymarchCB->Update(common);
		// (52e) t2: the penumbra radii (null without Soft Shadows; also clears the RT caster tiles the march may have had there)
		// t1 replaces the march's caster mask / (53g) cascades; t3 the (53g) gate's mask: cleared
		ID3D11ShaderResourceView* smoothSrvs[4] = { depth.depthSRV, rawShadowsTexture->srv.get(), soft ? penumbraTexture->srv.get() : nullptr, nullptr };
		context->CSSetShaderResources(0, 4, smoothSrvs);
		auto finalUav = screenSpaceShadowsTexture->uav.get();
		context->CSSetUnorderedAccessViews(0, 1, &finalUav, nullptr);
		context->CSSetShader(smoothShader, nullptr, 0);
		context->Dispatch(((uint)viewportSize[0] + 7) / 8, ((uint)viewportSize[1] + 7) / 8, 1);

		context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);

		if (globals::state->FrameAnnotationsOn())
			globals::state->EndPerfEvent();
	}

	ID3D11ShaderResourceView* views[4]{ nullptr, nullptr, nullptr, nullptr };
	context->CSSetShaderResources(0, 4, views);  // (47r) t2 too, (53b) t3

	context->CSSetShader(nullptr, nullptr, 0);

	ID3D11SamplerState* sampler = nullptr;
	context->CSSetSamplers(0, 1, &sampler);

	buffer = nullptr;
	context->CSSetConstantBuffers(1, 1, &buffer);
}

void ScreenSpaceShadows::Prepass()
{
	auto context = globals::d3d::context;

	float white[4] = { 1, 1, 1, 1 };
	context->ClearUnorderedAccessViewFloat(screenSpaceShadowsTexture->uav.get(), white);

	deferredThisFrame = false;
	if (auto sky = globals::game::sky) {
		if (bendSettings.Enable && sky->mode.get() == RE::Sky::Mode::kFull && !globals::game::isVR &&
			globals::features::rayTracing.loaded && globals::features::rayTracing.ClaimScreenSpaceShadows()) {
			// (45k) Ray Tracing "non-RT casters only": drawn by Ray Tracing after its trace (DrawDeferred),
			// with its caster mask; it always draws them this frame, traced or not.
			deferredThisFrame = true;
		} else if (bendSettings.Enable && sky->mode.get() == RE::Sky::Mode::kFull) {
			// (45 SSS) Own row in the Performance Overlay's GPU table (was folded into "Other").
			Util::GpuPassTimers::GetSingleton()->Begin(Util::GpuBucket::ScreenSpaceShadows);
			DrawShadows();
			Util::GpuPassTimers::GetSingleton()->End(Util::GpuBucket::ScreenSpaceShadows);
		}
	}

	auto view = screenSpaceShadowsTexture->srv.get();
	context->PSSetShaderResources(45, 1, &view);
}

void ScreenSpaceShadows::DrawDeferred(ID3D11ShaderResourceView* a_rtMask, float a_contactScale, float a_biasConstant, float a_biasPerUnit, ID3D11ShaderResourceView* a_rtTiles)
{
	if (!deferredThisFrame)
		return;
	deferredThisFrame = a_rtMask != nullptr;  // CompileRaymarchShaders builds the mask variant only when it is used
	auto context = globals::d3d::context;
	// The texture is bound to PS t45 (Prepass); a UAV write needs it unbound.
	ID3D11ShaderResourceView* nullPs[1]{};
	context->PSSetShaderResources(45, 1, nullPs);
	bendSettings.RtContactScale = a_contactScale;
	bendSettings.RtBiasConstant = a_biasConstant;
	bendSettings.RtBiasPerUnit = a_biasPerUnit;
	Util::GpuPassTimers::GetSingleton()->Begin(Util::GpuBucket::ScreenSpaceShadows);
	DrawShadows(a_rtMask, a_rtMask ? a_rtTiles : nullptr);
	Util::GpuPassTimers::GetSingleton()->End(Util::GpuBucket::ScreenSpaceShadows);
	bendSettings.RtContactScale = 0.0f;
	deferredThisFrame = false;
	auto view = screenSpaceShadowsTexture->srv.get();
	context->PSSetShaderResources(45, 1, &view);
}

namespace
{
	// (45o) Settings version (JSON only; BendSettings is the shader's constant buffer). 2 = 45o.
	constexpr int kSettingsVersion = 2;
}

void ScreenSpaceShadows::LoadSettings(json& o_json)
{
	bendSettings = o_json;
	bendSettings.EdgeSmoothing = 1;  // (45o) always on
	// (47q) World-Space Thickness removed: the original Bend math for everyone.
	if (o_json.is_object() && o_json.contains("WorldSpaceThickness") && o_json["WorldSpaceThickness"].is_number() && o_json["WorldSpaceThickness"].get<double>() != 0.0)
		logger::info("[ScreenSpaceShadows] World-Space Thickness was on: removed in 47q (the original contact shadow math is used)");
	// (45o) Once: Shadow Contrast and Surface Thickness take the current defaults (2.5 / 0.01); the rest stays.
	const int savedVersion = o_json.is_object() && o_json.contains("SettingsVersion") && o_json["SettingsVersion"].is_number_integer() ? o_json["SettingsVersion"].get<int>() : 1;
	if (o_json.is_object() && !o_json.empty() && savedVersion < kSettingsVersion) {
		const BendSettings defaults{};
		logger::info("[ScreenSpaceShadows] Settings from before 45o: Shadow Contrast {:.2f} -> {:.2f}, Surface Thickness {:.3f} -> {:.3f}",
			bendSettings.ShadowContrast, defaults.ShadowContrast, bendSettings.SurfaceThickness, defaults.SurfaceThickness);
		bendSettings.ShadowContrast = defaults.ShadowContrast;
		bendSettings.SurfaceThickness = defaults.SurfaceThickness;
	}
}

void ScreenSpaceShadows::SaveSettings(json& o_json)
{
	o_json = bendSettings;
	o_json["SettingsVersion"] = kSettingsVersion;
}

void ScreenSpaceShadows::RestoreDefaultSettings()
{
	bendSettings = {};
}

bool ScreenSpaceShadows::HasShaderDefine(RE::BSShader::Type)
{
	return true;
}

void ScreenSpaceShadows::SetupResources()
{
	raymarchCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<RaymarchCB>());

	{
		auto device = globals::d3d::device;

		D3D11_SAMPLER_DESC samplerDesc = {};
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_BORDER;
		samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_BORDER;
		samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_BORDER;
		samplerDesc.MaxAnisotropy = 1;
		samplerDesc.MinLOD = 0;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		samplerDesc.BorderColor[0] = 1.0f;
		samplerDesc.BorderColor[1] = 1.0f;
		samplerDesc.BorderColor[2] = 1.0f;
		samplerDesc.BorderColor[3] = 1.0f;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, &pointBorderSampler));
	}

	{
		auto renderer = globals::game::renderer;
		auto shadowMask = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kSHADOW_MASK];

		D3D11_TEXTURE2D_DESC texDesc{};
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};

		shadowMask.texture->GetDesc(&texDesc);
		shadowMask.SRV->GetDesc(&srvDesc);

		texDesc.Format = DXGI_FORMAT_R8_UNORM;
		texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

		srvDesc.Format = texDesc.Format;

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
			.Format = texDesc.Format,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = 0 }
		};
		screenSpaceShadowsTexture = std::make_unique<Texture2D>(texDesc);
		screenSpaceShadowsTexture->CreateSRV(srvDesc);
		screenSpaceShadowsTexture->CreateUAV(uavDesc);

		// (45 SSS) Edge Smoothing source. Same format; the final texture keeps its name, format and t45 slot.
		rawShadowsTexture = std::make_unique<Texture2D>(texDesc);
		rawShadowsTexture->CreateSRV(srvDesc);
		rawShadowsTexture->CreateUAV(uavDesc);
	}
}
bool ScreenSpaceShadows::EnsurePenumbraTexture()
{
	if (penumbraTexture)
		return true;
	if (!rawShadowsTexture)
		return false;
	try {
		// (52e) Same size as the ray march output; R8_UNORM holds radius / 8 px (1/32 px steps).
		D3D11_TEXTURE2D_DESC texDesc = rawShadowsTexture->desc;
		texDesc.Format = DXGI_FORMAT_R8_UNORM;
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = texDesc.Format;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = 1;
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = texDesc.Format;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		auto texture = std::make_unique<Texture2D>(texDesc);
		texture->CreateSRV(srvDesc);
		texture->CreateUAV(uavDesc);
		penumbraTexture = std::move(texture);
	} catch (const std::exception& e) {
		logger::warn("[ScreenSpaceShadows] Soft Shadows unavailable: the penumbra texture could not be created ({})", e.what());
		bendSettings.EnableSoftShadows = 0;
		return false;
	}
	return true;
}

void ScreenSpaceShadows::PrecompileAllVariants()
{
	// (54o) SAMPLE_COUNT follows the render size (GetScaledSampleCount: Sample Count 1..4 x 60 x sqrt(render area / 1080p), in steps of 8),
	// and the render size follows the upscaler mode (render scale 1/3 .. 1 of the output: DLSS / FSR Ultra Performance .. native; no free
	// scale exists). Every step of 8 between the smallest and the largest count this output size can reach, for the main ray march, the
	// Ray Tracing caster-mask one (or VR's right eye) and Contact Only's, at the game start (the one compile queue): a DLSS mode or Sample
	// Count change takes made objects. Bounds with a margin (scale 0.3) for the SDKs' rounding of the render size.
	const float2 output = globals::state->screenSize;
	if (output.x <= 0.0f || output.y <= 0.0f)
		return;
	const float areaScale = std::sqrt(output.x * output.y / (1920.0f * 1080.0f));
	auto quantize = [](float a_count) { return std::max(((static_cast<uint>(std::round(a_count)) + 7u) / 8u) * 8u, 8u); };
	const uint lowest = quantize(1.0f * 60.0f * 0.3f * areaScale);
	const uint highest = quantize(4.0f * 60.0f * 1.0f * areaScale);
	const bool terrainBlending = globals::features::terrainBlending.loaded;
	const bool mask = !globals::game::isVR && globals::features::rayTracing.loaded;
	const bool contact = !globals::game::isVR && globals::features::volumetricShadows.loaded;
	std::uint32_t queued = 0;
	for (uint count = lowest; count <= highest; count += 8u) {
		const auto sampleCount = std::format("{}", count);
		std::vector<std::pair<const char*, const char*>> defines{ { "SAMPLE_COUNT", sampleCount.c_str() } };
		if (terrainBlending)
			defines.push_back({ "TERRAIN_BLENDING", "" });
		Util::PrecompileShaderVariant(L"Data\\Shaders\\ScreenSpaceShadows\\RaymarchCS.hlsl", defines, "cs_5_0");
		++queued;
		if (mask) {
			auto maskDefines = defines;
			maskDefines.push_back({ "RT_CASTER_MASK", "" });
			Util::PrecompileShaderVariant(L"Data\\Shaders\\ScreenSpaceShadows\\RaymarchCS.hlsl", maskDefines, "cs_5_0");
			++queued;
		}
		if (globals::game::isVR) {
			auto rightDefines = defines;
			rightDefines.push_back({ "RIGHT", "" });
			Util::PrecompileShaderVariant(L"Data\\Shaders\\ScreenSpaceShadows\\RaymarchCS.hlsl", rightDefines, "cs_5_0");
			++queued;
		}
		if (contact) {
			std::vector<std::pair<const char*, const char*>> contactDefines{ { "SAMPLE_COUNT", sampleCount.c_str() }, { "SSS_CONTACT_ONLY", "" } };
			if (terrainBlending)
				contactDefines.push_back({ "TERRAIN_BLENDING", "" });
			Util::PrecompileShaderVariant(L"Data\\Shaders\\ScreenSpaceShadows\\RaymarchCS.hlsl", contactDefines, "cs_5_0");
			++queued;
		}
	}
	// (stage C) Edge Smoothing, both History Reset builds (the getter appends HR_ONE_RULE last).
	for (const bool oneRule : { false, true }) {
		std::vector<std::pair<const char*, const char*>> edgeDefines;
		if (globals::features::terrainBlending.loaded)
			edgeDefines.push_back({ "TERRAIN_BLENDING", "" });
		if (oneRule)
			edgeDefines.push_back({ "HR_ONE_RULE", "" });
		Util::PrecompileShaderVariant(L"Data\\Shaders\\ScreenSpaceShadows\\EdgeSmoothCS.hlsl", edgeDefines, "cs_5_0");
	}
	logger::info("[Precompile] Screen-Space Shadows: SAMPLE_COUNT {}..{} for a {}x{} output: {} ray march variants", lowest, highest, output.x, output.y, queued);
}

void ScreenSpaceShadows::PrecompileLazy()
{
	// (54o) Feature::PrecompileLazy: the variants the current settings draw, at the current render size (SAMPLE_COUNT); every other size
	// is made at the game start (PrecompileAllVariants), so a render-size change takes a made object.
	GetComputeEdgeSmooth();
	if (!bendSettings.Enable)
		return;
	const bool saved = deferredThisFrame;
	// The RT caster-mask variant when Ray Tracing may claim these shadows (it is drawn from DrawDeferred with the mask).
	deferredThisFrame = !globals::game::isVR && globals::features::rayTracing.loaded && globals::features::rayTracing.settings.Enabled;
	CompileRaymarchShaders();
	deferredThisFrame = saved;
	auto& volumetricShadows = globals::features::volumetricShadows;
	if (volumetricShadows.loaded && volumetricShadows.settings.SssContactOnly && volumetricShadows.settings.SoftSunShadows)
		GetComputeRaymarchContact();
}
