#include "LightLimitFix.h"
#include "Features/Upscaling/WorldCamera.h"  // (54o) the one world-camera read
#include "InverseSquareLighting.h"
#include "LinearLighting.h"
#include "RayTracing.h"
#include "RayTracing/Wind.h"

#include "Shadercache.h"
#include "State.h"
#include "Utils/GpuTimers.h"
#include "Utils/FrameTrace.h"
#include "Utils/LightCensus.h"
#include "Utils/LightRegistry.h"
#include "WindowLight.h"

// (53q) 256 = MAX_CLUSTER_LIGHTS in LightLimitFix/Common.hlsli (ClusterCullingCS keeps up to that many per cluster; 128 here sized the
// shared index pool for half of it: a full scene could run past its end, the excess indices lost).
static constexpr uint CLUSTER_MAX_LIGHTS = 256;
static constexpr uint MAX_LIGHTS = 1024;

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	LightLimitFix::Settings,
	EnableContactShadows,
	LightsVisualisationMode,
	LightCensusKey,
	KeepSlotlessLit,
	PresenceFade,
	KeepLitBeyondShadowDistance)

void LightLimitFix::DrawSettings()
{
	auto shaderCache = globals::shaderCache;

	// (47m) Statistics closed by default.
	if (ImGui::TreeNodeEx("Statistics")) {
		ImGui::Text(std::format("Clustered Light Count : {}", lightCount).c_str());
		// (53q)
		ImGui::Text(std::format("Shadow Lights Kept Without a Slot : {}", slotlessKept).c_str());
		ImGui::Text(std::format("Lights Fading : {} (of which copies of lights that left: {})", presenceFading, presenceCopies).c_str());

		ImGui::TreePop();
	}

	// (53q) Pop-in fixes (each off = 53p for its item).
	ImGui::Checkbox("Lights Without a Shadow Slot: Keep Lit", &settings.KeepSlotlessLit);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text(
			"The game gives only a few shadow-casting lights a shadow map at a time. A shadow light that loses its slot\n"
			"(you turn away, another light takes it) used to switch off completely, so the room's light jumped.\n"
			"On: it stays lit as an ordinary light. With Ray Tracing point-light shadows it keeps a traced shadow.\n"
			"While it has no slot and ray tracing is off, it has no shadow map and can shine through walls within its rooms.\n"
			"Spot and window-beam shadow lights are not affected. Off: as before.");
	}
	// (53s) Keep Lit: Also Beyond Shadow Distance (indented under Keep Lit; off = 53r).
	{
		ImGui::BeginDisabled(!settings.KeepSlotlessLit);
		ImGui::Indent();
		ImGui::Checkbox("Keep Lit: Also Beyond Shadow Distance", &settings.KeepLitBeyondShadowDistance);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text(
				"A room's main shadow-casting light (a hearth, a big fixture light) went dark when you were farther away than the game's\n"
				"shadow distance, while the ordinary lights around it stayed lit: the game fades its shadow lights out there.\n"
				"On: such a light fades with distance like an ordinary light instead (indoors by the cell's light fade distances,\n"
				"outdoors by the game's light distance settings), so a far fireplace room stays lit. Inside the shadow distance\n"
				"nothing changes. Ray Tracing traces it like the other lights when it is within reach.\n"
				"Off: 53r.");
		}
		ImGui::Unindent();
		ImGui::EndDisabled();
	}
	ImGui::Checkbox("Lights Fade In and Out", &settings.PresenceFade);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text(
			"Static lights (candles, braziers, lamps) fade in over about a quarter second when the game starts drawing them\n"
			"or their distance fade jumps, and fade out when the game stops drawing them, instead of popping.\n"
			"Lights carried by characters, the player's, spell lights and lights that move are not delayed. Off: as before.");
	}
	// (S2.2 C2) Without Ray Tracing its Lights page is absent: the shared switch is shown here (saved in the "Light Registry" block).
	if (!globals::features::rayTracing.loaded) {
		auto& registry = Util::LightRegistry::Get();
		ImGui::Checkbox("Classify Lights During Loading", &registry.ClassifyDuringLoading());
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text(
				"Governs both Light Limit Fix and Ray Tracing. Every light of a new place is identified (fixture, carried torch, spell ...)\n"
				"behind the loading screen, and lights streaming in outdoors within a small per-frame time budget, nearest first, so carried\n"
				"and spell lights wait at most a frame or two in Lights Fade In and Out (longer only in a burst of new lights, or while their\n"
				"mesh is still loading). Off: as before (a few new lights identified per frame after you arrive).");
		}
		ImGui::TextWrapped("Status: %s", registry.ClassifyStatus().c_str());
	}

	// (47i) (47m) "Skip Engine Water Point-Light Highlights" is permanent (its switch removed): Hooks.cpp skips the engine's
	// water point-light highlight passes, kStrictFlagSkipWaterSpecular is always set.

	///////////////////////////////
	ImGui::SeparatorText("Debug");

	if (ImGui::TreeNode("Light Limit Visualization")) {
		ImGui::Checkbox("Enable Lights Visualisation", &settings.EnableLightsVisualisation);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Enables visualization of the light limit\n");
		}

		{
			static const char* comboOptions[] = { "Light Limit", "Strict Lights Count", "Clustered Lights Count", "Shadow Mask" };
			ImGui::Combo("Lights Visualisation Mode", (int*)&settings.LightsVisualisationMode, comboOptions, 4);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text(
					" - Visualise the light limit. Red when the \"strict\" light limit is reached (portal-strict lights).\n"
					" - Visualise the number of strict lights.\n"
					" - Visualise the number of clustered lights.\n"
					" - Visualize the Shadow Mask.\n");
			}
		}
		currentEnableLightsVisualisation = settings.EnableLightsVisualisation;
		if (previousEnableLightsVisualisation != currentEnableLightsVisualisation) {
			// (54o) LLFDEBUG is an engine-shader define (Lighting, Effect, RunGrass read it), not a global one: it no longer replaces the
			// global "Shader Defines" (which every utility shader's compile key holds), so the precompiled utility objects stay valid. The
			// engine shaders it changes are dropped and queued again (the game draws its own shaders until they are ready).
			globals::state->llfDebugDefine.store(settings.EnableLightsVisualisation, std::memory_order_relaxed);
			shaderCache->Clear(RE::BSShader::Type::Lighting);
			shaderCache->Clear(RE::BSShader::Type::Effect);
			shaderCache->Clear(RE::BSShader::Type::Grass);
			previousEnableLightsVisualisation = currentEnableLightsVisualisation;
		}

		ImGui::TreePop();
	}

	// (45o) Light Census: one-shot JSON of every light in use (for designing RT point-light shadows).
	if (ImGui::TreeNode("Diagnostics")) {
		Util::LightCensus::DrawSettings(settings.LightCensusKey, capturingLightCensusKey);
		ImGui::TreePop();
	}
}

LightLimitFix::PerFrame LightLimitFix::GetCommonBufferData()
{
	PerFrame perFrame{};
	perFrame.EnableLightsVisualisation = settings.EnableLightsVisualisation;
	perFrame.LightsVisualisationMode = settings.LightsVisualisationMode;
	std::copy(clusterSize, clusterSize + 3, perFrame.ClusterSize);
	return perFrame;
}

void LightLimitFix::SetupResources()
{
	auto screenSize = globals::state->screenSize;
	if (REL::Module::IsVR())
		screenSize.x *= .5;
	clusterSize[0] = ((uint)screenSize.x + 63) / 64;
	clusterSize[1] = ((uint)screenSize.y + 63) / 64;
	clusterSize[2] = 32;
	uint clusterCount = clusterSize[0] * clusterSize[1] * clusterSize[2];

	{
		clusterBuildingCS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\LightLimitFix\\ClusterBuildingCS.hlsl", {}, "cs_5_0");
		clusterCullingCS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\LightLimitFix\\ClusterCullingCS.hlsl", {}, "cs_5_0");

		lightBuildingCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<LightBuildingCB>());
		lightCullingCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<LightCullingCB>());
	}

	{
		D3D11_BUFFER_DESC sbDesc{};
		sbDesc.Usage = D3D11_USAGE_DEFAULT;
		sbDesc.CPUAccessFlags = 0;
		sbDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		sbDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.FirstElement = 0;

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = DXGI_FORMAT_UNKNOWN;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uavDesc.Buffer.FirstElement = 0;
		uavDesc.Buffer.Flags = 0;

		std::uint32_t numElements = clusterCount;

		sbDesc.StructureByteStride = sizeof(ClusterAABB);
		sbDesc.ByteWidth = sizeof(ClusterAABB) * numElements;
		clusters = eastl::make_unique<Buffer>(sbDesc);
		srvDesc.Buffer.NumElements = numElements;
		clusters->CreateSRV(srvDesc);
		uavDesc.Buffer.NumElements = numElements;
		clusters->CreateUAV(uavDesc);

		numElements = 1;
		sbDesc.StructureByteStride = sizeof(uint32_t);
		sbDesc.ByteWidth = sizeof(uint32_t) * numElements;
		lightIndexCounter = eastl::make_unique<Buffer>(sbDesc);
		srvDesc.Buffer.NumElements = numElements;
		lightIndexCounter->CreateSRV(srvDesc);
		uavDesc.Buffer.NumElements = numElements;
		lightIndexCounter->CreateUAV(uavDesc);

		numElements = clusterCount * CLUSTER_MAX_LIGHTS;
		sbDesc.StructureByteStride = sizeof(uint32_t);
		sbDesc.ByteWidth = sizeof(uint32_t) * numElements;
		lightIndexList = eastl::make_unique<Buffer>(sbDesc);
		srvDesc.Buffer.NumElements = numElements;
		lightIndexList->CreateSRV(srvDesc);
		uavDesc.Buffer.NumElements = numElements;
		lightIndexList->CreateUAV(uavDesc);

		numElements = clusterCount;
		sbDesc.StructureByteStride = sizeof(LightGrid);
		sbDesc.ByteWidth = sizeof(LightGrid) * numElements;
		lightGrid = eastl::make_unique<Buffer>(sbDesc);
		srvDesc.Buffer.NumElements = numElements;
		lightGrid->CreateSRV(srvDesc);
		uavDesc.Buffer.NumElements = numElements;
		lightGrid->CreateUAV(uavDesc);
	}

	{
		D3D11_BUFFER_DESC sbDesc{};
		sbDesc.Usage = D3D11_USAGE_DYNAMIC;
		sbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		sbDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		sbDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		sbDesc.StructureByteStride = sizeof(LightData);
		sbDesc.ByteWidth = sizeof(LightData) * MAX_LIGHTS;
		lights = eastl::make_unique<Buffer>(sbDesc);

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc;
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.FirstElement = 0;
		srvDesc.Buffer.NumElements = MAX_LIGHTS;
		lights->CreateSRV(srvDesc);
	}

	{
		// (49b) Per light of the clustered buffer its Ray Tracing source id for the RT fog / particles (RTFogVisibility.hlsli t53; 0 = none):
		// the shadow tag's slot, or for a window beam (an untagged spot shadow light) its beam source. Never read by Lighting.
		D3D11_BUFFER_DESC sbDesc{};
		sbDesc.Usage = D3D11_USAGE_DYNAMIC;
		sbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		sbDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		sbDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		sbDesc.StructureByteStride = sizeof(uint32_t);
		sbDesc.ByteWidth = sizeof(uint32_t) * MAX_LIGHTS;
		fogLightIds = eastl::make_unique<Buffer>(sbDesc);
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc;
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.FirstElement = 0;
		srvDesc.Buffer.NumElements = MAX_LIGHTS;
		fogLightIds->CreateSRV(srvDesc);
	}

	if (globals::features::rayTracing.ContractInBuild()) {
		// (S4) The contract's word per light (t57). D1: all 0, written once at creation.
		D3D11_BUFFER_DESC sbDesc{};
		sbDesc.Usage = D3D11_USAGE_DEFAULT;
		sbDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		sbDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		sbDesc.StructureByteStride = sizeof(uint32_t);
		sbDesc.ByteWidth = sizeof(uint32_t) * MAX_LIGHTS;
		const std::vector<uint32_t> zeros(MAX_LIGHTS, 0u);
		D3D11_SUBRESOURCE_DATA init{ zeros.data(), 0, 0 };
		contractWords = eastl::make_unique<Buffer>(sbDesc, &init);
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc;
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.FirstElement = 0;
		srvDesc.Buffer.NumElements = MAX_LIGHTS;
		contractWords->CreateSRV(srvDesc);
		logger::info("[LightLimitFix] Visibility contract: policy words (t57, {} lights) created", MAX_LIGHTS);
	}

	{
		strictLightDataCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<StrictLightDataCB>());
	}
}

void LightLimitFix::LoadSettings(json& o_json)
{
	settings = o_json;
}

void LightLimitFix::SaveSettings(json& o_json)
{
	o_json = settings;
}

void LightLimitFix::RestoreDefaultSettings()
{
	settings = {};
}

RE::NiNode* GetParentRoomNode(RE::NiAVObject* object)
{
	if (object == nullptr) {
		return nullptr;
	}

	static const auto* roomRtti = REL::Relocation<const RE::NiRTTI*>{ RE::NiRTTI_BSMultiBoundRoom }.get();
	static const auto* portalRtti = REL::Relocation<const RE::NiRTTI*>{ RE::NiRTTI_BSPortalSharedNode }.get();

	const auto* rtti = object->GetRTTI();
	if (rtti == roomRtti || rtti == portalRtti) {
		return static_cast<RE::NiNode*>(object);
	}

	return GetParentRoomNode(object->parent);
}

void LightLimitFix::BSLightingShader_SetupGeometry_Before(RE::BSRenderPass* a_pass)
{
	auto shaderCache = globals::shaderCache;

	if (!shaderCache->IsEnabled())
		return;

	strictLightDataTemp.NumStrictLights = 0;
	strictLightDataTemp.ShadowBitMask = 0;
	// (47h) Ray Tracing wrote this frame's sun shadow mask and "Sun Shadow: Depth Check for Translucent Surfaces" is on.
	strictLightDataTemp.Flags = globals::features::rayTracing.loaded && globals::features::rayTracing.SunMaskDepthCheckActive() ? kStrictFlagSunDepthCheck : 0u;
	strictLightDataTemp.Flags |= kStrictFlagSkipWaterSpecular;  // (47i) fixed (47m): Skip Engine Water Point-Light Highlights is permanent
	// (53p) Hair and See-through Surfaces: Own RT Shadow Only (Lighting.hlsl: forward / hair fragments, point and sun).
	if (globals::features::rayTracing.loaded && globals::features::rayTracing.OwnRtShadowOnly())
		strictLightDataTemp.Flags |= kStrictFlagOwnRtOnly;
	// (53w) Hair and Eyes: Shadow of the Surface Just Behind (only with Own RT Shadow Only).
	if (globals::features::rayTracing.loaded && globals::features::rayTracing.OwnRtNearby())
		strictLightDataTemp.Flags |= kStrictFlagNearby;
	// (53aj) Hair: Own Shadow Rays: this frame's hair layer at t56 (kStrictFlagHairOwn and its tag; 0 when not bound).
	if (globals::features::rayTracing.loaded)
		strictLightDataTemp.Flags |= globals::features::rayTracing.HairOwnStrictBits();
	// (A2) New Rules: Skin Marks Without Subsurface Scattering (bit 22; A1 reserved 17 - 19 and 21).
	if (globals::features::rayTracing.loaded)
		strictLightDataTemp.Flags |= globals::features::rayTracing.SkinMarkStrictBits();
	// (S4) The visibility contract (New build only; 0 otherwise): arm bit 5, view bits 6 - 9, forward records valid bit 15.
	if (globals::features::rayTracing.loaded)
		strictLightDataTemp.Flags |= globals::features::rayTracing.ContractStrictBits();
	// (A1) Ray Tracing's sun area (band.y 0 = no RT sun mask this frame); also uploaded once at the deferred pass start (UploadA1SunOwner).
	FillA1SunOwner();

	strictLightDataTemp.RoomIndex = -1;
	if (!roomNodes.empty()) {
		if (RE::NiNode* roomNode = GetParentRoomNode(a_pass->geometry)) {
			if (auto it = roomNodes.find(roomNode); it != roomNodes.cend()) {
				strictLightDataTemp.RoomIndex = it->second;
			}
		}
	}
}

void LightLimitFix::BSLightingShader_SetupGeometry_GeometrySetupConstantPointLights(RE::BSRenderPass* a_pass)
{
	auto& isl = globals::features::inverseSquareLighting;

	auto accumulator = *globals::game::currentAccumulator.get();
	bool inWorld = accumulator->GetRuntimeData().activeShadowSceneNode == globals::game::smState->shadowSceneNode[0];

	strictLightDataTemp.NumStrictLights = inWorld ? 0 : (a_pass->numLights - 1);

	for (uint32_t i = 0; i < strictLightDataTemp.NumStrictLights; i++) {
		auto bsLight = a_pass->sceneLights[i + 1];
		auto niLight = bsLight->light.get();

		auto& runtimeData = niLight->GetLightRuntimeData();

		LightData light{};
		light.color = { runtimeData.diffuse.red, runtimeData.diffuse.green, runtimeData.diffuse.blue };
		light.lightFlags = std::bit_cast<LightFlags>(runtimeData.ambient.red);
		WindowLight::ApplyToLight(niLight, light.color);  // (50c) window light: this frame's window colour (others untouched)

		if (isl.loaded) {
			const float rawPeak = std::max({ light.color.x, light.color.y, light.color.z });  // (53i) before ProcessLight normalises it
			isl.ProcessLight(light, bsLight, niLight);
			if (!WindowLight::IsWindowLight(niLight)) {
				isl.ApplyLampFalloff(light);           // (50c) Lamp Falloff (0 = Game: nothing changes)
				isl.ApplyNearLampCap(light, rawPeak);  // (53i) Cap Brightness Near Lamps
			}
		} else {
			light.radius = runtimeData.radius.x;
			// light.color *= runtimeData.fade;
			light.fade = runtimeData.fade;
		}

		light.fade *= bsLight->lodDimmer;

		SetLightPosition(light, niLight->world.translate, inWorld);

		if (i < a_pass->numShadowLights) {
			auto* shadowLight = static_cast<RE::BSShadowLight*>(bsLight);
			GET_INSTANCE_MEMBER(shadowLightIndex, shadowLight);
			light.shadowMaskIndex = shadowLightIndex;
			light.lightFlags.set(LightFlags::Shadow);
		}
		light.rtShadow = globals::features::rayTracing.PointLightTag(bsLight);  // (46b) strict (interior) lights: 0 until 46c

		strictLightDataTemp.StrictLights[i] = light;
	}

	for (uint32_t i = 0; i < a_pass->numShadowLights; i++) {
		auto bsLight = a_pass->sceneLights[i + 1];
		auto* shadowLight = static_cast<RE::BSShadowLight*>(bsLight);
		GET_INSTANCE_MEMBER(shadowLightIndex, shadowLight);
		strictLightDataTemp.ShadowBitMask |= (1 << shadowLightIndex);
	}
}

void LightLimitFix::BSLightingShader_SetupGeometry_After(RE::BSRenderPass*)
{
	auto shaderCache = globals::shaderCache;
	auto context = globals::d3d::context;
	auto smState = globals::game::smState;

	if (!shaderCache->IsEnabled())
		return;

	auto accumulator = *globals::game::currentAccumulator.get();

	auto shadowSceneNode = smState->shadowSceneNode[0];

	const auto isEmpty = strictLightDataTemp.NumStrictLights == 0;
	const bool isWorld = accumulator->GetRuntimeData().activeShadowSceneNode == shadowSceneNode;
	const auto roomIndex = strictLightDataTemp.RoomIndex;
	const auto shadowBitMask = strictLightDataTemp.ShadowBitMask;
	const auto strictFlags = strictLightDataTemp.Flags;  // (47h)

	if (!isEmpty || (isEmpty && !wasEmpty) || isWorld != wasWorld || previousRoomIndex != roomIndex || shadowBitMask != previousShadowBitMask ||
		strictFlags != previousStrictFlags || strictLightDataTemp.A1SunOwnerRect != previousA1SunOwnerRect ||
		strictLightDataTemp.A1SunOwnerBand != previousA1SunOwnerBand) {
		strictLightDataCB->Update(strictLightDataTemp);
		wasEmpty = isEmpty;
		wasWorld = isWorld;
		previousRoomIndex = roomIndex;
		previousShadowBitMask = shadowBitMask;
		previousStrictFlags = strictFlags;
		previousA1SunOwnerRect = strictLightDataTemp.A1SunOwnerRect;  // (A1 items 1 / 4)
		previousA1SunOwnerBand = strictLightDataTemp.A1SunOwnerBand;
	}

	if (frameChecker.IsNewFrame()) {
		ID3D11Buffer* buffer = { strictLightDataCB->CB() };
		context->PSSetConstantBuffers(3, 1, &buffer);
	}
}

void LightLimitFix::FillLightData(RE::BSLight* a_bsLight, RE::NiLight* a_niLight, LightData& o_light)
{
	// (46b) Factored out of UpdateLights (unchanged): Ray Tracing's point-light selection uses the same numbers.
	auto& isl = globals::features::inverseSquareLighting;
	auto& runtimeData = a_niLight->GetLightRuntimeData();

	o_light.color = { runtimeData.diffuse.red, runtimeData.diffuse.green, runtimeData.diffuse.blue };
	o_light.lightFlags = std::bit_cast<LightFlags>(runtimeData.ambient.red);
	WindowLight::ApplyToLight(a_niLight, o_light.color);  // (50c) window light: this frame's window colour (others untouched)

	if (isl.loaded) {
		const float rawPeak = std::max({ o_light.color.x, o_light.color.y, o_light.color.z });  // (53i) before ProcessLight normalises it
		isl.ProcessLight(o_light, a_bsLight, a_niLight);
		if (!WindowLight::IsWindowLight(a_niLight)) {
			isl.ApplyLampFalloff(o_light);           // (50c) Lamp Falloff (0 = Game: nothing changes)
			isl.ApplyNearLampCap(o_light, rawPeak);  // (53i) Cap Brightness Near Lamps
		}
	} else {
		o_light.radius = runtimeData.radius.x;
		// light.color *= runtimeData.fade;
		o_light.fade = runtimeData.fade;
	}

	o_light.fade *= EffectiveLodDimmer(a_bsLight);  // (53s) Keep Lit: Also Beyond Shadow Distance (else the engine's lodDimmer)

	if (a_bsLight->IsShadowLight()) {
		auto* shadowLight = static_cast<RE::BSShadowLight*>(a_bsLight);
		GET_INSTANCE_MEMBER(shadowLightIndex, shadowLight);
		o_light.shadowMaskIndex = shadowLightIndex;
		// (53q) Lights Without a Shadow Slot: Keep Lit: an omni / hemi shadow light without a slot (255) is an ordinary light (no Shadow flag;
		// the 255 stays as the mark, Lighting reads the index only with the flag). Spot / directional: the flag stays (dropped as before).
		const bool keepLit = shadowLightIndex == 255 && KeepSlotlessLitActive() && !shadowLight->IsDirectionalLight() && !shadowLight->IsSpotLight();
		if (!keepLit)
			o_light.lightFlags.set(LightFlags::Shadow);
	}
}

bool LightLimitFix::KeepSlotlessLitActive()
{
	const auto& llf = globals::features::lightLimitFix;
	return llf.loaded && llf.settings.KeepSlotlessLit;
}

// (S2.1) Moved to the light registry (Util::LightRegistry; the frozen pre-S2.1 copy in Utils/LegacyLights.cpp). One-line forwarders.
float LightLimitFix::EffectiveLodDimmer(RE::BSLight* a_light)
{
	return Util::LightRegistry::Get().EffectiveLodDimmer(a_light);
}

float LightLimitFix::OrdinaryLodDimmer(const RE::BSLight* a_light)
{
	return Util::LightRegistry::Registry::OrdinaryLodDimmer(a_light);
}

float LightLimitFix::PresenceShare(const RE::BSLight* a_light)
{
	return Util::LightRegistry::Get().PresenceShare(a_light);
}

/// (53q) The census categories whose lights move with someone or are not static world lights (Lights Fade In and Out passes them through).
static bool PresenceDynamicCategory(Util::LightCensus::Category a_category)
{
	using C = Util::LightCensus::Category;
	return a_category == C::Actor || a_category == C::Player || a_category == C::Effect || a_category == C::WindowBeam;
}

void LightLimitFix::SetLightPosition(LightLimitFix::LightData& a_light, RE::NiPoint3 a_initialPosition, bool a_cached)
{
	for (int eyeIndex = 0; eyeIndex < eyeCount; eyeIndex++) {
		RE::NiPoint3 eyePosition;

		if (a_cached) {
			eyePosition = eyePositionCached[eyeIndex];
		} else {
			eyePosition = UpscalingCamera::GetWorldCamera(eyeIndex).eyePosition;  // (54o) the world camera (off: the shadow state's, as before)
		}

		auto worldPos = a_initialPosition - eyePosition;
		a_light.positionWS[eyeIndex].data.x = worldPos.x;
		a_light.positionWS[eyeIndex].data.y = worldPos.y;
		a_light.positionWS[eyeIndex].data.z = worldPos.z;
	}
}

void LightLimitFix::Prepass()
{
	auto context = globals::d3d::context;

	auto state = globals::state;

	state->BeginPerfEvent("LightLimitFix Prepass");
	UpdateLights();

	ID3D11ShaderResourceView* views[3]{};
	views[0] = lights->srv.get();
	views[1] = lightIndexList->srv.get();
	views[2] = lightGrid->srv.get();
	context->PSSetShaderResources(35, ARRAYSIZE(views), views);
	// (49b) The RT fog / particle source id of each light (Effect.hlsl via RTFogVisibility.hlsli).
	ID3D11ShaderResourceView* fogIdsView = fogLightIds ? fogLightIds->srv.get() : nullptr;
	context->PSSetShaderResources(53, 1, &fogIdsView);
	if (contractWords) {  // (S4) the contract's policy words (New build only)
		ID3D11ShaderResourceView* wordsView = contractWords->srv.get();
		context->PSSetShaderResources(57, 1, &wordsView);
	}

	state->EndPerfEvent();
}

bool LightLimitFix::IsValidLight(RE::BSLight* a_light)
{
	return a_light && !a_light->light->GetFlags().any(RE::NiAVObject::Flag::kHidden);
}

bool LightLimitFix::IsGlobalLight(RE::BSLight* a_light)
{
	return !(a_light->portalStrict || !a_light->portalGraph);
}

void LightLimitFix::PostPostLoad()
{
	Hooks::Install();
}

void LightLimitFix::DataLoaded()
{
	auto iMagicLightMaxCount = globals::game::gameSettingCollection->GetSetting("iMagicLightMaxCount");
	iMagicLightMaxCount->data.i = MAXINT32;
	logger::info("[LLF] Unlocked magic light limit");
}

void LightLimitFix::ClearShaderCache()
{
	if (clusterBuildingCS) {
		clusterBuildingCS->Release();
		clusterBuildingCS = nullptr;
	}
	if (clusterCullingCS) {
		clusterCullingCS->Release();
		clusterCullingCS = nullptr;
	}
	clusterBuildingCS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\LightLimitFix\\ClusterBuildingCS.hlsl", {}, "cs_5_0");
	clusterCullingCS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\LightLimitFix\\ClusterCullingCS.hlsl", {}, "cs_5_0");
}

namespace RE
{
	class BSMultiBoundRoom : public NiNode
	{};
}

void LightLimitFix::UpdateLights()
{
	// (50c) Window Light: this frame's window colours and region-tied lights, before any light is read below (or by Ray Tracing).
	WindowLight::BeginFrame();

	// Cache data since cameraData can become invalid in first-person

	for (int eyeIndex = 0; eyeIndex < eyeCount; eyeIndex++) {
		const auto eyePosition = UpscalingCamera::GetWorldCamera(eyeIndex).posAdjust;  // (54o) the same world camera as SetLightPosition (off: PerFrame, as before)
		eyePositionCached[eyeIndex] = { eyePosition.x, eyePosition.y, eyePosition.z };
	}

	eastl::vector<LightData> lightsData{};
	lightsData.reserve(MAX_LIGHTS);
	fogIdsData.clear();  // (49b)
	contractData.clear();  // (R6 settings)

	// Process point lights

	roomNodes.clear();

	auto addRoom = [&](RE::NiNode* node, LightData& light) {
		uint8_t roomIndex = 0;
		if (auto it = roomNodes.find(node); it == roomNodes.cend()) {
			roomIndex = static_cast<uint8_t>(roomNodes.size());
			roomNodes.insert_or_assign(node, roomIndex);
		} else {
			roomIndex = it->second;
		}
		light.roomFlags.SetBit(roomIndex, 1);
	};

	// (45o) Light Census: the light behind every buffer entry, and the skipped ones (only while capturing / tracing).
	const bool census = Util::LightCensus::WantsSources();
	std::vector<RE::BSLight*> censusUsed;
	std::vector<std::pair<RE::BSLight*, Util::LightCensus::DropReason>> censusDropped;
	auto censusDrop = [&](RE::BSLight* a_light, Util::LightCensus::DropReason a_reason) {
		if (census)
			censusDropped.emplace_back(a_light, a_reason);
	};

	auto& rayTracing = globals::features::rayTracing;
	// (53q) A1 Lights Without a Shadow Slot: Keep Lit (one entry per light: the de-duplication); A2 Lights Fade In and Out (this frame's step).
	const bool keepSlotless = settings.KeepSlotlessLit;
	const bool presenceOn = settings.PresenceFade;
	seenLights.clear();
	slotlessKept = 0;
	presenceCopies = 0;
	presenceFading = 0;
	// (S2.1) A2's table, clock and snap moved verbatim to the light registry (Utils/LightRegistryCore.h PresenceTable). While the Mirror Check
	// runs, the frozen pre-S2.1 statements (Utils/LegacyLights) run beside it on their own state and their result is the one used.
	auto& registry = Util::LightRegistry::Get();
	auto& livePresence = registry.Presence();
	auto& legacyPresence = registry.LegacyPresence();
	const bool mirror = registry.MirrorActive();
	const auto presenceNow = std::chrono::steady_clock::now();
	{
		LightRegistryCore::FrameInputs in;
		in.now = presenceNow;
		in.on = presenceOn;
		if (auto* player = RE::PlayerCharacter::GetSingleton()) {
			in.havePlayer = true;
			if (auto* parentCell = player->GetParentCell()) {
				in.cell = parentCell;
				in.interior = parentCell->IsInteriorCell();
			}
			in.world = player->GetWorldspace();
			const RE::NiPoint3 playerPos = player->GetPosition();
			in.playerPos[0] = playerPos.x;
			in.playerPos[1] = playerPos.y;
			in.playerPos[2] = playerPos.z;
		}
		livePresence.BeginStep(in);
	}
	if (mirror) {
		Util::LightRegistry::Registry::MirrorTimer timer(true);
		legacyPresence.Begin(presenceNow, presenceOn);
		if (legacyPresence.presenceSnap != livePresence.Snap() || std::bit_cast<std::uint32_t>(legacyPresence.presenceAlpha) != std::bit_cast<std::uint32_t>(livePresence.Alpha()) ||
			legacyPresence.presenceFrame != livePresence.Frame() || legacyPresence.presence.size() != livePresence.Size())
			registry.Mismatch(Util::LightRegistry::Kind::PresenceLight,
				[&] { return std::format("frame step: registry snap {} alpha {:08X} frame {} entries {}, legacy snap {} alpha {:08X} frame {} entries {}", livePresence.Snap(),
					std::bit_cast<std::uint32_t>(livePresence.Alpha()), livePresence.Frame(), livePresence.Size(), legacyPresence.presenceSnap,
					std::bit_cast<std::uint32_t>(legacyPresence.presenceAlpha), legacyPresence.presenceFrame, legacyPresence.presence.size()); });
	}
	// (S2.2 C2) Classify Lights During Loading (new): the light registry reads new lights; A2 only uses the cache.
	std::uint32_t presenceBudget = Util::LightRegistry::Get().ConsumerClassifyBudget(kPresenceClassifyBudget);
	const std::uint32_t censusFrame = globals::state->frameCount;
	const auto lit = [](const LightData& a_light) {
		return (a_light.color.x + a_light.color.y + a_light.color.z) * a_light.fade > 1e-4 && a_light.radius > 1e-4;
	};

	auto addLight = [&](RE::BSLight* bsLight) {
		if (!bsLight)
			return;
		auto niLight = bsLight->light.get();
		if (!niLight) {
			censusDrop(bsLight, Util::LightCensus::DropReason::NoNiLight);
			return;
		}
		if (!IsValidLight(bsLight)) {
			censusDrop(bsLight, Util::LightCensus::DropReason::Hidden);
			return;
		}
		// (53q) A1: a light in both engine lists is uploaded once (a slotless shadow light is no longer dropped from one of them).
		if (keepSlotless && !seenLights.insert(bsLight).second)
			return;
		LightData light{};
		FillLightData(bsLight, niLight, light);

		// (S2.1) p: the registry's entry; q: the frozen copy's (Mirror Check only).
		Util::LightRegistry::LiveTable::Entry* p = nullptr;
		LegacyLights::Presence* q = nullptr;
		bool presenceFresh = false;
		bool legacyFresh = false;
		if (presenceOn) {
			p = livePresence.Touch(bsLight, niLight, presenceFresh);
			if (mirror) {
				Util::LightRegistry::Registry::MirrorTimer timer(true);
				q = legacyPresence.Touch(bsLight, niLight, legacyFresh);
			}
		}

		if (!IsGlobalLight(bsLight)) {
			if (p)
				Util::LightRegistry::LiveTable::BeginRooms(p);
			if (q)
				q->roomCount = 0;
			// List of BSMultiBoundRooms affected by a light
			for (const auto& roomPtr : bsLight->rooms) {
				addRoom(roomPtr, light);
				RE::NiNode* roomNode = roomPtr;
				if (p)
					Util::LightRegistry::LiveTable::AddRoom(p, roomNode);
				if (q && q->roomCount < q->rooms.size())
					q->rooms[q->roomCount++] = roomNode;
			}
			// List of BSPortals affected by a light
			for (const auto& portalPtr : bsLight->portals) {
				RE::NiNode* node = portalPtr->portalSharedNode.get();
				addRoom(node, light);
				if (p)
					Util::LightRegistry::LiveTable::AddRoom(p, node);
				if (q && q->roomCount < q->rooms.size())
					q->rooms[q->roomCount++] = node;
			}
			if (p)
				Util::LightRegistry::LiveTable::SetRoomsOverflow(p, bsLight->rooms.size() + bsLight->portals.size());
			if (q)
				q->roomsOverflow = bsLight->rooms.size() + bsLight->portals.size() > q->rooms.size();
			light.lightFlags.set(LightFlags::PortalStrict);
		}

		// Check for inactive shadow light. (53q) A slotless omni / hemi shadow light with Keep Lit has no Shadow flag (FillLightData): kept.
		if (light.shadowMaskIndex == 255 && light.lightFlags.any(LightFlags::Shadow)) {
			censusDrop(bsLight, Util::LightCensus::DropReason::InactiveShadow);
			if (p)
				Util::LightRegistry::LiveTable::NotUploaded(p);  // not uploaded: no copy when it leaves (as before)
			if (q)
				q->frame = 0;
			return;
		}
		if (light.shadowMaskIndex == 255 && bsLight->IsShadowLight())
			++slotlessKept;

		SetLightPosition(light, niLight->world.translate);
		light.rtShadow = rayTracing.PointLightTag(bsLight);  // (46b) 0 unless this frame's trace has a shadow source for it

		if (p) {
			// (53q) A2: the light's lodDimmer smoothed (static lights), its last lit look kept for the frames it reads as faded out.
			// (S2.1) The census is asked once (it spends the shared budget): when the entry that decides (the frozen copy's while the Mirror
			// Check runs) is not classified yet.
			bool classifyCalled = false;
			bool classifyOk = false;
			bool classifyDynamic = false;
			if (q ? !q->classified : !p->classified) {
				classifyCalled = true;
				Util::LightCensus::Category category = Util::LightCensus::Category::Unknown;
				classifyOk = Util::LightCensus::ClassifyCached(bsLight, light.radius, censusFrame, presenceBudget, category);
				classifyDynamic = classifyOk && PresenceDynamicCategory(category);
			}
			const float lod = EffectiveLodDimmer(bsLight);  // (53s) the same value FillLightData used
			const RE::NiPoint3 anchor = niLight->parent ? niLight->parent->world.translate : niLight->world.translate;
			LightRegistryCore::LightInputs in;
			in.lit = lit(light);
			in.lod = lod;
			in.anchor[0] = anchor.x;
			in.anchor[1] = anchor.y;
			in.anchor[2] = anchor.z;
			in.worldPos[0] = niLight->world.translate.x;
			in.worldPos[1] = niLight->world.translate.y;
			in.worldPos[2] = niLight->world.translate.z;
			LightData liveLight = light;
			bool fading = false;
			bool keep = livePresence.Step(
				p, presenceFresh, liveLight, in, [&](bool& o_dynamic) {
					if (!classifyCalled)
						return false;
					o_dynamic = classifyDynamic;
					return classifyOk;
				},
				fading);
			if (q) {
				Util::LightRegistry::Registry::MirrorTimer timer(true);
				LightData legacyLight = light;
				bool legacyFading = false;
				const bool legacyKeep = legacyPresence.Step(q, legacyFresh, legacyLight, niLight, lod, in.lit, classifyCalled && classifyOk, classifyDynamic, legacyFading);
				const char* field = nullptr;
				const bool sameLight = Util::LightRegistry::SameLight(liveLight, legacyLight, &field);
				if (legacyKeep != keep || legacyFading != fading || legacyFresh != presenceFresh || !sameLight ||
					std::bit_cast<std::uint32_t>(q->level) != std::bit_cast<std::uint32_t>(p->level) || std::bit_cast<std::uint32_t>(q->target) != std::bit_cast<std::uint32_t>(p->target) ||
					q->classified != p->classified || q->dynamic != p->dynamic || q->hasData != p->hasData || q->shadowFlag != p->shadowFlag)
					registry.Mismatch(Util::LightRegistry::Kind::PresenceLight,
						[&] { return std::format("light {:016X} (NiLight {:016X}): registry keep {} fading {} fresh {} level {:08X} target {:08X} classified {} dynamic {} data {} shadow {}; "
									"legacy keep {} fading {} fresh {} level {:08X} target {:08X} classified {} dynamic {} data {} shadow {}; first light field differing: {}; "
									"registry light [{}], legacy light [{}]",
							reinterpret_cast<std::uintptr_t>(bsLight), reinterpret_cast<std::uintptr_t>(niLight), keep, fading, presenceFresh, std::bit_cast<std::uint32_t>(p->level),
							std::bit_cast<std::uint32_t>(p->target), p->classified, p->dynamic, p->hasData, p->shadowFlag, legacyKeep, legacyFading, legacyFresh,
							std::bit_cast<std::uint32_t>(q->level), std::bit_cast<std::uint32_t>(q->target), q->classified, q->dynamic, q->hasData, q->shadowFlag,
							sameLight ? "none" : field, Util::LightRegistry::LightText(liveLight), Util::LightRegistry::LightText(legacyLight)); });
				// Legacy wins (S21.4).
				liveLight = legacyLight;
				keep = legacyKeep;
				fading = legacyFading;
			}
			light = liveLight;
			if (!keep) {
				censusDrop(bsLight, Util::LightCensus::DropReason::FadedOut);
				return;
			}
			if (fading)
				++presenceFading;
		}

		if (lit(light)) {
			lightsData.push_back(light);
			fogIdsData.push_back(rayTracing.FogLightId(bsLight));  // (49b)
			contractData.push_back(rayTracing.R6ContractWord(bsLight));  // (R6 settings; 54m: 0 also for a light the trace does not cover) word 0: the user's Player / Spell-Effect knob left it out
			if (census)
				censusUsed.push_back(bsLight);
		} else {
			censusDrop(bsLight, Util::LightCensus::DropReason::FadedOut);
		}
	};

	// (S2.1) The frame's light list from the light registry (activeLights, then activeShadowLights; verified against this feature's own walk
	// while the Mirror Check runs).
	{
		static thread_local std::vector<RE::BSLight*> frameLights;
		registry.ConsumerLights("Light Limit Fix", frameLights);
		for (auto* bsLight : frameLights)
			addLight(bsLight);
	}

	// (53q) A2: copies of static lights that left the engine's lists this frame fade out (their last look, position and rooms; the tag of a
	// ray-traced source still fading out for them). The light itself may be gone: its address is only a key here.
	if (presenceOn)
		Util::LightCensus::TrimClassifierCache(censusFrame, 600);  // (also without Ray Tracing, which trims it too)
	if (presenceOn) {
		auto emitCopy = [&](const RE::BSLight* a_key, const LightData& a_data, float a_level, const RE::NiPoint3& a_pos, bool a_portalStrict, std::uint8_t a_roomCount,
							auto&& a_room) {
			LightData light = a_data;
			light.fade = a_data.fade * a_level;
			light.roomFlags = uint32_t(0);
			if (a_portalStrict)
				for (std::uint8_t r = 0; r < a_roomCount; ++r)
					addRoom(a_room(r), light);
			SetLightPosition(light, a_pos);
			light.rtShadow = rayTracing.PointLightTagGone(a_key);
			if (lit(light) && lightsData.size() < MAX_LIGHTS) {
				lightsData.push_back(light);
				fogIdsData.push_back(0u);
				contractData.push_back(rayTracing.R6ContractWord(a_key));  // (R6 settings; 54m: 0 also for a light the trace does not cover)
				++presenceCopies;
				++presenceFading;
			}
		};
		static thread_local std::vector<Util::LightRegistry::Copy> liveCopies;
		static thread_local std::vector<LegacyLights::Copy> legacyCopies;
		liveCopies.clear();
		livePresence.Copies([&](const Util::LightRegistry::Copy& a_copy) { liveCopies.push_back(a_copy); });
		if (mirror) {
			Util::LightRegistry::Registry::MirrorTimer timer(true);
			legacyPresence.Copies(legacyCopies);
			std::size_t differ = legacyCopies.size() == liveCopies.size() ? SIZE_MAX : std::min(legacyCopies.size(), liveCopies.size());
			for (std::size_t i = 0; differ == SIZE_MAX && i < liveCopies.size(); ++i) {
				const auto& a = liveCopies[i];
				const auto& b = legacyCopies[i];
				bool same = a.light == b.light && std::bit_cast<std::uint32_t>(a.level) == std::bit_cast<std::uint32_t>(b.level) && Util::LightRegistry::SameLight(a.data, b.data) &&
				            std::memcmp(a.pos, &b.pos, sizeof(a.pos)) == 0 && a.portalStrict == b.portalStrict && a.roomCount == b.roomCount;
				for (std::uint8_t r = 0; same && r < a.roomCount; ++r)
					same = a.rooms[r] == b.rooms[r];
				if (!same)
					differ = i;
			}
			if (differ != SIZE_MAX || legacyPresence.presence.size() != livePresence.Size())
				registry.Mismatch(Util::LightRegistry::Kind::PresenceCopies,
					[&] { return std::format("registry {} copies ({} entries), legacy {} ({} entries); first difference at {}: registry [{}] level {:08X}, legacy [{}] level {:08X}", liveCopies.size(),
						livePresence.Size(), legacyCopies.size(), legacyPresence.presence.size(), differ,
						differ < liveCopies.size() ? std::format("{:016X} {}", reinterpret_cast<std::uintptr_t>(liveCopies[differ].light), Util::LightRegistry::LightText(liveCopies[differ].data)) : std::string("-"),
						differ < liveCopies.size() ? std::bit_cast<std::uint32_t>(liveCopies[differ].level) : 0u,
						differ < legacyCopies.size() ? std::format("{:016X} {}", reinterpret_cast<std::uintptr_t>(legacyCopies[differ].light), Util::LightRegistry::LightText(legacyCopies[differ].data)) : std::string("-"),
						differ < legacyCopies.size() ? std::bit_cast<std::uint32_t>(legacyCopies[differ].level) : 0u); });
		}
		if (mirror) {
			// Legacy wins (S21.4).
			for (const auto& c : legacyCopies)
				emitCopy(c.light, c.data, c.level, c.pos, c.portalStrict, c.roomCount, [&](std::uint8_t r) { return c.rooms[r]; });
		} else {
			for (const auto& c : liveCopies)
				emitCopy(static_cast<const RE::BSLight*>(c.light), c.data, c.level, RE::NiPoint3(c.pos[0], c.pos[1], c.pos[2]), c.portalStrict, c.roomCount,
					[&](std::uint8_t r) { return static_cast<RE::NiNode*>(const_cast<void*>(c.rooms[r])); });
		}
	}
	registry.SweepPresenceShare();  // (S2.1-fix) the Mirror Check: PresenceShare of every key, as Ray Tracing will read it next frame
	registry.ReleaseFrame();  // (S2.1) the last consumer of the frame's list

	auto context = globals::d3d::context;

	lightCount = std::min((uint)lightsData.size(), MAX_LIGHTS);

	if (census)
		Util::LightCensus::OnLightsGathered(censusUsed, censusDropped, lightsData.data(), sizeof(LightData), lightCount);

	D3D11_MAPPED_SUBRESOURCE mapped;
	DX::ThrowIfFailed(context->Map(lights->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
	size_t bytes = sizeof(LightData) * lightCount;
	memcpy_s(mapped.pData, bytes, lightsData.data(), bytes);
	context->Unmap(lights->resource.get(), 0);
	// (53h) Ray Tracing's reflection lamp list reads these (the next trace; relative to this eye).
	lastLights.assign(lightsData.begin(), lightsData.begin() + lightCount);
	lastLightsEye = eyePositionCached[0];
	// (R6, specs\spec-r6-r8.md 2.4) New Rules: Light Selection: every uploaded light's word carries U = 1 (an unanswered light takes the remainder ratio,
	// Heitz, Hill & McGuire, I3D 2018) on frames whose trace went out with the producer's table; all 0 again (written once) when it stops.
	if (contractWords) {
		const bool r6 = globals::features::rayTracing.R6ContractWordsThisFrame();
		if (r6 || contractWordsR6) {
			// (R6 settings) U = 1 per light, except a light the user's Player / Spell-Effect Lights Cast RT Shadows knob leaves out (0: the old shadows).
			static const std::vector<uint32_t> zeros(MAX_LIGHTS, 0u);
			if (r6)
				contractData.resize(std::max<size_t>(lightCount, 1u), 1u);
			const uint32_t* words = r6 ? contractData.data() : zeros.data();
			D3D11_BOX box{ 0, 0, 0, static_cast<UINT>(sizeof(uint32_t) * (r6 ? std::max(lightCount, 1u) : MAX_LIGHTS)), 1, 1 };
			context->UpdateSubresource(contractWords->resource.get(), 0, &box, words, 0, 0);
			contractWordsR6 = r6;
		}
	}
	if (fogLightIds) {  // (49b)
		fogIdsData.resize(lightCount, 0u);  // one id per light (0 = none)
		DX::ThrowIfFailed(context->Map(fogLightIds->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
		const size_t idBytes = sizeof(uint32_t) * std::min<size_t>(lightCount, fogIdsData.size());
		if (idBytes)
			memcpy_s(mapped.pData, idBytes, fogIdsData.data(), idBytes);
		context->Unmap(fogLightIds->resource.get(), 0);
	}

	UpdateStructure();
}

void LightLimitFix::UpdateStructure()
{
	auto context = globals::d3d::context;

	lightsNear = *globals::game::cameraNear;
	lightsFar = *globals::game::cameraFar;

	auto renderSize = Util::ConvertToDynamic(globals::state->screenSize);
	if (REL::Module::IsVR())
		renderSize.x *= .5;
	clusterSize[0] = ((uint)renderSize.x + 63) / 64;
	clusterSize[1] = ((uint)renderSize.y + 63) / 64;
	clusterSize[2] = 32;

	Util::GpuPassTimers::GetSingleton()->Begin(Util::GpuBucket::LightLimitFix);

	{
		LightBuildingCB updateData{};
		updateData.LightsNear = lightsNear;
		updateData.LightsFar = lightsFar;
		std::copy(clusterSize, clusterSize + 3, updateData.ClusterSize);

		lightBuildingCB->Update(updateData);

		ID3D11Buffer* buffer = lightBuildingCB->CB();
		context->CSSetConstantBuffers(0, 1, &buffer);

		ID3D11UnorderedAccessView* clusters_uav = clusters->uav.get();
		context->CSSetUnorderedAccessViews(0, 1, &clusters_uav, nullptr);

		context->CSSetShader(clusterBuildingCS, nullptr, 0);
		context->Dispatch(clusterSize[0], clusterSize[1], clusterSize[2]);

		ID3D11UnorderedAccessView* null_uav = nullptr;
		context->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);
	}

	{
		LightCullingCB updateData{};
		updateData.LightCount = lightCount;
		std::copy(clusterSize, clusterSize + 3, updateData.ClusterSize);

		lightCullingCB->Update(updateData);

		UINT counterReset[4] = { 0, 0, 0, 0 };
		context->ClearUnorderedAccessViewUint(lightIndexCounter->uav.get(), counterReset);

		ID3D11Buffer* buffer = lightCullingCB->CB();
		context->CSSetConstantBuffers(0, 1, &buffer);

		ID3D11ShaderResourceView* srvs[] = { clusters->srv.get(), lights->srv.get() };
		context->CSSetShaderResources(0, ARRAYSIZE(srvs), srvs);

		ID3D11UnorderedAccessView* uavs[] = { lightIndexCounter->uav.get(), lightIndexList->uav.get(), lightGrid->uav.get() };
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

		context->CSSetShader(clusterCullingCS, nullptr, 0);
		context->Dispatch((clusterSize[0] + 15) / 16, (clusterSize[1] + 15) / 16, (clusterSize[2] + 3) / 4);
	}

	Util::GpuPassTimers::GetSingleton()->End(Util::GpuBucket::LightLimitFix);

	context->CSSetShader(nullptr, nullptr, 0);

	ID3D11Buffer* null_buffer = nullptr;
	context->CSSetConstantBuffers(0, 1, &null_buffer);

	ID3D11ShaderResourceView* null_srvs[2] = { nullptr };
	context->CSSetShaderResources(0, 2, null_srvs);

	ID3D11UnorderedAccessView* null_uavs[3] = { nullptr };
	context->CSSetUnorderedAccessViews(0, 3, null_uavs, nullptr);

	// (45o) Light Census: copies the cluster grid for a capture or the F7 trace (does nothing otherwise).
	if (Util::LightCensus::Busy() || Util::FrameTrace::IsRecording() || censusRingActive) {
		Util::LightCensus::ClusterInputs inputs;
		inputs.grid = lightGrid->resource.get();
		inputs.indexList = lightIndexList->resource.get();
		inputs.counter = lightIndexCounter->resource.get();
		std::copy(clusterSize, clusterSize + 3, inputs.clusterSize);
		inputs.renderWidth = renderSize.x;
		inputs.renderHeight = renderSize.y;
		inputs.lightCount = lightCount;
		Util::LightCensus::OnClustersCulled(inputs);
		censusRingActive = Util::FrameTrace::IsRecording();
	}
}

void LightLimitFix::Hooks::BSLightingShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	auto& singleton = globals::features::lightLimitFix;
	singleton.BSLightingShader_SetupGeometry_Before(Pass);
	func(This, Pass, RenderFlags);
	// (47l) RT foliage sway: a tree-animated shape's wind constants, for the shapes Ray Tracing asked for (a flag test otherwise).
	RayTracingWind::OnSetupGeometry(Pass);
	singleton.BSLightingShader_SetupGeometry_After(Pass);
}

void LightLimitFix::Hooks::BSEffectShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	func(This, Pass, RenderFlags);
	auto& singleton = globals::features::lightLimitFix;
	singleton.BSLightingShader_SetupGeometry_Before(Pass);
	singleton.BSLightingShader_SetupGeometry_After(Pass);
};

void LightLimitFix::Hooks::BSWaterShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	func(This, Pass, RenderFlags);
	auto& singleton = globals::features::lightLimitFix;
	singleton.BSLightingShader_SetupGeometry_Before(Pass);
	singleton.BSLightingShader_SetupGeometry_After(Pass);
};

void LightLimitFix::FillA1SunOwner()
{
	// (A1 items 1 / 3 / 4) This frame's traced sun area, as CombineCS fades it (RayTracing::SunOwnerArea; band.y 0 = no RT sun mask this frame).
	float rect[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	float band = 0.0f, sunFade = 0.0f;
	if (!globals::features::rayTracing.loaded || !globals::features::rayTracing.SunOwnerArea(rect, band, sunFade))
		sunFade = 0.0f;
	strictLightDataTemp.A1SunOwnerRect = { rect[0], rect[1], rect[2], rect[3] };
	strictLightDataTemp.A1SunOwnerBand = { band, sunFade, 0.0f, 0.0f };
}

void LightLimitFix::UploadA1SunOwner()
{
	// (A1) At the start of the deferred G-buffer pass, after Ray Tracing merged this frame's sun (FinishPrepass): b3 holds this frame's area
	// before the first draw that reads it (Lighting, and grass, which reads b3 but never triggers the per-draw update below).
	if (!strictLightDataCB || !globals::shaderCache->IsEnabled())
		return;
	FillA1SunOwner();
	strictLightDataCB->Update(strictLightDataTemp);
	previousA1SunOwnerRect = strictLightDataTemp.A1SunOwnerRect;
	previousA1SunOwnerBand = strictLightDataTemp.A1SunOwnerBand;
	ID3D11Buffer* buffer = strictLightDataCB->CB();
	globals::d3d::context->PSSetConstantBuffers(3, 1, &buffer);
}
