#include "LightLimitFix.h"
#include "InverseSquareLighting.h"
#include "LinearLighting.h"
#include "RayTracing.h"
#include "RayTracing/Wind.h"

#include "Shadercache.h"
#include "State.h"
#include "Utils/GpuTimers.h"
#include "Utils/FrameTrace.h"
#include "Utils/LightCensus.h"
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
			globals::state->SetDefines(settings.EnableLightsVisualisation ? "LLFDEBUG" : "");
			shaderCache->Clear(RE::BSShader::Type::Lighting);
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
		strictFlags != previousStrictFlags) {
		strictLightDataCB->Update(strictLightDataTemp);
		wasEmpty = isEmpty;
		wasWorld = isWorld;
		previousRoomIndex = roomIndex;
		previousShadowBitMask = shadowBitMask;
		previousStrictFlags = strictFlags;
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

float LightLimitFix::EffectiveLodDimmer(RE::BSLight* a_light)
{
	const float lod = a_light->lodDimmer;
	const auto& llf = globals::features::lightLimitFix;
	if (!llf.loaded || !llf.settings.KeepSlotlessLit || !llf.settings.KeepLitBeyondShadowDistance || !a_light->IsShadowLight())
		return lod;
	auto* shadowLight = static_cast<RE::BSShadowLight*>(a_light);
	if (shadowLight->IsDirectionalLight() || shadowLight->IsSpotLight())
		return lod;
	// The larger of the two: with a slot inside the shadow distance the engine's is 1 (the ordinary fade is 1 there too: light fade begins
	// far beyond the shadow distance), past it the engine's falls to 0 and the ordinary one holds; no dip at the slot change either way.
	const float ordinary = OrdinaryLodDimmer(a_light);
	return std::max(std::isfinite(lod) ? lod : 0.0f, ordinary);
}

float LightLimitFix::OrdinaryLodDimmer(const RE::BSLight* a_light)
{
	struct FrameParams
	{
		std::uint32_t frame = UINT32_MAX;
		bool valid = false;
		bool interior = false;
		float start = 0.0f, end = 0.0f;
		RE::NiPoint3 camera{};
	};
	static FrameParams f;
	const std::uint32_t now = globals::state->frameCount;
	if (f.frame != now) {
		f.frame = now;
		f.valid = false;
		const auto cam = globals::game::frameBufferCached.GetCameraPosAdjust(0);
		f.camera = { cam.x, cam.y, cam.z };
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* cell = player ? player->GetParentCell() : nullptr;
		if (cell && cell->IsInteriorCell()) {
			// The cell's light fade distances, or its lighting template's when the cell inherits them (census: Avanchnzel's template 3000 / 4000
			// matches its ordinary lights' lodDimmer; Fort Dawnguard 31000 / 41000: ordinary lights at 5700 units stay at 1).
			const RE::INTERIOR_DATA* data = cell->GetLighting();
			if (data && data->lightingTemplateInheritanceFlags.any(RE::INTERIOR_DATA::Inherit::kLightFadeDistances)) {
				if (auto* tmpl = cell->GetRuntimeData().lightingTemplate)
					data = &tmpl->data;
			}
			if (data) {
				f.start = data->lightFadeStart;
				f.end = data->lightFadeEnd;
				f.interior = true;
				f.valid = std::isfinite(f.start) && std::isfinite(f.end) && f.end > f.start && f.start >= 0.0f;
			}
		} else {
			// The game's own light distance settings (the preference file's value wins, as in the game).
			const auto iniFloat = [](const char* a_name, float& o_value) {
				for (auto* collection : { static_cast<RE::INISettingCollection*>(globals::game::iniPrefSettingCollection), globals::game::iniSettingCollection }) {
					if (!collection)
						continue;
					if (auto* setting = collection->GetSetting(a_name)) {
						o_value = setting->data.f;
						return true;
					}
				}
				return false;
			};
			float start = 0.0f, range = 0.0f;
			if (iniFloat("fLightLODStartFade:Display", start) && iniFloat("fLightLODRange:Display", range)) {
				f.start = start;
				f.end = start + range;
				f.interior = false;
				f.valid = std::isfinite(f.start) && std::isfinite(f.end) && f.end > f.start && f.start >= 0.0f;
			}
		}
	}
	if (!f.valid || !a_light || !a_light->light)
		return 1.0f;
	const float d = a_light->light->world.translate.GetDistance(f.camera);
	if (!std::isfinite(d) || d <= f.start)
		return 1.0f;
	const float x = std::clamp((d - f.start) / (f.end - f.start), 0.0f, 1.0f);
	return f.interior ? 1.0f - x : 1.0f - x * x;
}

float LightLimitFix::PresenceShare(const RE::BSLight* a_light)
{
	const auto& llf = globals::features::lightLimitFix;
	if (!llf.loaded || !llf.settings.PresenceFade || !llf.presenceWasOn)
		return -1.0f;
	const auto it = llf.presence.find(a_light);
	if (it == llf.presence.end() || !it->second.hasData)
		return 0.0f;  // new to the lists (or never lit): it fades in from 0 at its next update
	const auto& p = it->second;
	if (p.dynamic || !(p.target > 1e-3f) || !std::isfinite(p.level))
		return 1.0f;  // passes through, or fading out (nothing to follow upward)
	return std::clamp(p.level / p.target, 0.0f, 1.0f);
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
			eyePosition = Util::GetEyePosition(eyeIndex);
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

	auto smState = globals::game::smState;

	auto shadowSceneNode = smState->shadowSceneNode[0];

	// Cache data since cameraData can become invalid in first-person

	for (int eyeIndex = 0; eyeIndex < eyeCount; eyeIndex++) {
		auto eyePosition = globals::game::frameBufferCached.GetCameraPosAdjust(eyeIndex);
		eyePositionCached[eyeIndex] = { eyePosition.x, eyePosition.y, eyePosition.z };
	}

	eastl::vector<LightData> lightsData{};
	lightsData.reserve(MAX_LIGHTS);
	fogIdsData.clear();  // (49b)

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
	const auto presenceNow = std::chrono::steady_clock::now();
	const double presenceDt = presenceLast.time_since_epoch().count() != 0 ? std::chrono::duration<double>(presenceNow - presenceLast).count() : 1e9;
	presenceLast = presenceNow;
	if (++presenceFrame == 0)
		presenceFrame = 1;
	// No fades (copies cleared, every light at its lodDimmer): just switched on, after a pause / loading screen, on an interior / worldspace
	// change, or a jump of the player (fast travel within a worldspace).
	bool presenceSnap = !presenceWasOn || !(presenceDt <= kPresenceGapSeconds);
	{
		const void* cell = nullptr;
		const void* world = nullptr;
		bool interior = false;
		RE::NiPoint3 playerPos = presencePlayer;
		if (auto* player = RE::PlayerCharacter::GetSingleton()) {
			if (auto* parentCell = player->GetParentCell()) {
				cell = parentCell;
				interior = parentCell->IsInteriorCell();
			}
			world = player->GetWorldspace();
			playerPos = player->GetPosition();
		}
		if ((cell != presenceCell && (interior || presenceInterior)) || world != presenceWorld || !(playerPos.GetDistance(presencePlayer) <= kPresenceJumpUnits))
			presenceSnap = true;
		presenceCell = cell;
		presenceWorld = world;
		presenceInterior = interior;
		presencePlayer = playerPos;
	}
	presenceWasOn = presenceOn;
	if (!presenceOn && !presence.empty())
		presence.clear();
	const float presenceAlpha = presenceSnap ? 1.0f : static_cast<float>(1.0 - std::exp(-std::clamp(presenceDt, 0.0, kPresenceGapSeconds) / kPresenceSeconds));
	std::uint32_t presenceBudget = kPresenceClassifyBudget;
	const std::uint32_t censusFrame = globals::state->frameCount;
	const auto lit = [](const LightData& a_light) {
		return (a_light.color.x + a_light.color.y + a_light.color.z) * a_light.fade > 1e-4 && a_light.radius > 1e-4;
	};

	auto addLight = [&](const RE::NiPointer<RE::BSLight>& e) {
		auto bsLight = e.get();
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

		Presence* p = nullptr;
		bool presenceFresh = false;
		if (presenceOn) {
			p = &presence[bsLight];
			presenceFresh = p->niLight != niLight;
			if (presenceFresh) {
				*p = Presence{};
				p->niLight = niLight;
			}
		}

		if (!IsGlobalLight(bsLight)) {
			if (p)
				p->roomCount = 0;
			// List of BSMultiBoundRooms affected by a light
			for (const auto& roomPtr : bsLight->rooms) {
				addRoom(roomPtr, light);
				if (p && p->roomCount < p->rooms.size())
					p->rooms[p->roomCount++] = roomPtr;
			}
			// List of BSPortals affected by a light
			for (const auto& portalPtr : bsLight->portals) {
				RE::NiNode* node = portalPtr->portalSharedNode.get();
				addRoom(node, light);
				if (p && p->roomCount < p->rooms.size())
					p->rooms[p->roomCount++] = node;
			}
			if (p)
				p->roomsOverflow = bsLight->rooms.size() + bsLight->portals.size() > p->rooms.size();
			light.lightFlags.set(LightFlags::PortalStrict);
		}

		// Check for inactive shadow light. (53q) A slotless omni / hemi shadow light with Keep Lit has no Shadow flag (FillLightData): kept.
		if (light.shadowMaskIndex == 255 && light.lightFlags.any(LightFlags::Shadow)) {
			censusDrop(bsLight, Util::LightCensus::DropReason::InactiveShadow);
			if (p)
				p->frame = 0;  // not uploaded: no copy when it leaves (as before)
			return;
		}
		if (light.shadowMaskIndex == 255 && bsLight->IsShadowLight())
			++slotlessKept;

		SetLightPosition(light, niLight->world.translate);
		light.rtShadow = rayTracing.PointLightTag(bsLight);  // (46b) 0 unless this frame's trace has a shadow source for it

		if (p) {
			// (53q) A2: the light's lodDimmer smoothed (static lights), its last lit look kept for the frames it reads as faded out.
			if (!p->classified) {
				Util::LightCensus::Category category = Util::LightCensus::Category::Unknown;
				if (Util::LightCensus::ClassifyCached(bsLight, light.radius, censusFrame, presenceBudget, category)) {
					p->classified = true;
					p->dynamic = PresenceDynamicCategory(category);
				}
			}
			const RE::NiPoint3 anchor = niLight->parent ? niLight->parent->world.translate : niLight->world.translate;
			const bool moved = !presenceFresh && !(anchor.GetDistance(p->anchor) <= kPresenceMoveUnits);
			p->anchor = anchor;
			const float lod = EffectiveLodDimmer(bsLight);  // (53s) the same value FillLightData used
			float target = 0.0f;
			if (lit(light) && std::isfinite(lod) && lod > 1e-3f) {
				p->data = light;
				p->data.fade = light.fade / lod;
				p->hasData = true;
				p->pos = niLight->world.translate;
				p->portalStrict = light.lightFlags.any(LightFlags::PortalStrict);
				target = lod;
			} else if (p->hasData) {
				// Faded out now: the kept look with this frame's rooms, shadow fields, tag and position.
				LightData kept = p->data;
				std::copy_n(light.positionWS, 2, kept.positionWS);
				kept.roomFlags = light.roomFlags;
				kept.lightFlags = light.lightFlags;
				kept.shadowMaskIndex = light.shadowMaskIndex;
				kept.rtShadow = light.rtShadow;
				light = kept;
			}
			const bool pass = presenceSnap || p->dynamic || moved;
			p->level = pass ? target : p->level + (target - p->level) * presenceAlpha;
			p->target = target;  // (53s) PresenceShare
			p->frame = presenceFrame;
			p->shadowFlag = light.lightFlags.any(LightFlags::Shadow);
			if (!p->hasData) {
				censusDrop(bsLight, Util::LightCensus::DropReason::FadedOut);
				return;
			}
			light.fade = p->data.fade * p->level;
			if (std::abs(p->level - target) > 0.01f * std::max(target, 0.05f))
				++presenceFading;
		}

		if (lit(light)) {
			lightsData.push_back(light);
			fogIdsData.push_back(rayTracing.FogLightId(bsLight));  // (49b)
			if (census)
				censusUsed.push_back(bsLight);
		} else {
			censusDrop(bsLight, Util::LightCensus::DropReason::FadedOut);
		}
	};

	for (auto& e : shadowSceneNode->GetRuntimeData().activeLights) {
		addLight(e);
	}
	for (auto& e : shadowSceneNode->GetRuntimeData().activeShadowLights) {
		addLight(e);
	}

	// (53q) A2: copies of static lights that left the engine's lists this frame fade out (their last look, position and rooms; the tag of a
	// ray-traced source still fading out for them). The light itself may be gone: its address is only a key here.
	if (presenceOn)
		Util::LightCensus::TrimClassifierCache(censusFrame, 600);  // (also without Ray Tracing, which trims it too)
	if (presenceOn) {
		for (auto it = presence.begin(); it != presence.end();) {
			auto& p = it->second;
			if (p.frame == presenceFrame) {
				++it;
				continue;
			}
			if (presenceSnap || p.frame == 0 || p.dynamic || !p.hasData || p.shadowFlag || p.roomsOverflow) {
				it = presence.erase(it);
				continue;
			}
			p.level -= p.level * presenceAlpha;
			if (!(p.level >= kPresenceDrop)) {
				it = presence.erase(it);
				continue;
			}
			LightData light = p.data;
			light.fade = p.data.fade * p.level;
			light.roomFlags = uint32_t(0);
			if (p.portalStrict)
				for (std::uint8_t r = 0; r < p.roomCount; ++r)
					addRoom(p.rooms[r], light);
			SetLightPosition(light, p.pos);
			light.rtShadow = rayTracing.PointLightTagGone(it->first);
			if (lit(light) && lightsData.size() < MAX_LIGHTS) {
				lightsData.push_back(light);
				fogIdsData.push_back(0u);
				++presenceCopies;
				++presenceFading;
			}
			++it;
		}
	}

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
