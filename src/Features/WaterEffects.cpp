#include "WaterEffects.h"

#include <DDSTextureLoader.h>

#include "Utils/Batch39Engine.h"
#include "Utils/OcclusionOwners.h"  // (A1 item 10)
#include "Utils/WaterReflections.h"

void WaterEffects::SetupResources()
{
	auto device = globals::d3d::device;
	auto context = globals::d3d::context;

	DirectX::CreateDDSTextureFromFile(device, context, L"Data\\Shaders\\WaterEffects\\watercaustics.dds", nullptr, causticsView.put());
}

void WaterEffects::Prepass()
{
	auto context = globals::d3d::context;
	auto srv = causticsView.get();
	context->PSSetShaderResources(65, 1, &srv);
}

bool WaterEffects::HasShaderDefine(RE::BSShader::Type)
{
	return true;
}

void WaterEffects::DrawSettings()
{
	// (A1 item 10) Common/OcclusionOwners.hlsli kA1FlagCausticsSun (Batch39Flags bit 17).
	ImGui::Checkbox("Caustics Follow the Sun", &OcclusionOwners::settings.CausticsSun);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("On (default): the light patterns on the bottom are the ones the surface focuses along the sun's refracted direction, so");
		ImGui::Text("  they shift with the sun's angle, and the sharp pattern softens with the length of the light's path in water (a low");
		ImGui::Text("  sun gives softer caustics). Off: 54n (projected straight down, faded by depth only).");
	}
	Batch39Engine::DrawWaterReflectionSettings();
	WaterReflections::DrawSettings();  // (52f)
}

void WaterEffects::SaveSettings(json& o_json)
{
	o_json["CausticsFollowSun"] = OcclusionOwners::settings.CausticsSun;  // (A1 item 10)
}

void WaterEffects::LoadSettings(json& o_json)
{
	if (o_json.is_object() && o_json.contains("CausticsFollowSun") && o_json["CausticsFollowSun"].is_boolean())
		OcclusionOwners::settings.CausticsSun = o_json["CausticsFollowSun"].get<bool>();
}

void WaterEffects::RestoreDefaultSettings()
{
	OcclusionOwners::settings.CausticsSun = OcclusionOwners::Settings{}.CausticsSun;
}
