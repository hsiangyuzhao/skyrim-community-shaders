#include "ExtendedMaterials.h"
#include "Utils/OcclusionOwners.h"  // (A1 item 6)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ExtendedMaterials::Settings,
	EnableComplexMaterial,
	EnableParallax,
	EnableTerrain,
	EnableHeightBlending,
	EnableShadows,
	ExtendShadows,
	EnableParallaxWarpingFix)

void ExtendedMaterials::DataLoaded()
{
	if (&settings.EnableTerrain) {
		if (auto bLandSpecular = globals::game::iniSettingCollection->GetSetting("bLandSpecular:Landscape"); bLandSpecular) {
			if (!bLandSpecular->data.b) {
				logger::info("[CPM] Changing bLandSpecular from {} to {} to support Terrain Parallax", bLandSpecular->data.b, true);
				bLandSpecular->data.b = true;
			}
		}
	}
}

void ExtendedMaterials::DrawSettings()
{
	if (ImGui::TreeNodeEx("Complex Material", ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::Checkbox("Enable Complex Material", (bool*)&settings.EnableComplexMaterial);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text(
				"Enables support for the Complex Material specification which makes use of the environment mask. "
				"This includes parallax, as well as more realistic metals and specular reflections. "
				"May lead to some warped textures on modded content which have an invalid alpha channel in their environment mask. ");
		}

		ImGui::Spacing();
		ImGui::Spacing();
		ImGui::TreePop();
	}

	if (ImGui::TreeNodeEx("Parallax", ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::Checkbox("Enable Parallax", (bool*)&settings.EnableParallax);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Enables parallax on standard meshes made for parallax.");
		}

		if (ImGui::Checkbox("Enable Legacy Terrain", (bool*)&settings.EnableTerrain)) {
			if (settings.EnableTerrain) {
				DataLoaded();
			}
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text(
				"Enables terrain parallax using the alpha channel of each landscape texture. "
				"Therefore, all landscape textures must support parallax for this effect to work properly. ");
		}
		ImGui::Checkbox("Enable Terrain Height Blending", (bool*)&settings.EnableHeightBlending);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Enables landscape texture blending based on parallax. ");
		}
		ImGui::Checkbox("Enable Parallax Warping Fix", (bool*)&settings.EnableParallaxWarpingFix);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Enables a fix reducing parallax scale on curved and smooth normal triangles.");
		}

		ImGui::Spacing();
		ImGui::Spacing();
		ImGui::TreePop();
	}

	if (ImGui::TreeNodeEx("Approximate Soft Shadows", ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::Checkbox("Enable Shadows", (bool*)&settings.EnableShadows);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text(
				"Enables cheap soft shadows when using parallax. "
				"This applies to all directional and point lights. ");
		}
		ImGui::Checkbox("Extend Shadows", (bool*)&settings.ExtendShadows);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text(
				"Extends parallax shadows beyond the range of parallax. Small performance impact.");
		}

		ImGui::Spacing();
		ImGui::Spacing();
		ImGui::TreePop();
	}

	// (A1 item 6) Common/OcclusionOwners.hlsli kA1FlagSpecularAA (Batch39Flags bit 20). Saved in this feature's JSON ("SpecularAA").
	if (ImGui::TreeNodeEx("Specular Anti-Aliasing", ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::Checkbox("Specular Anti-Aliasing (Base Materials)", &OcclusionOwners::settings.SpecularAA);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Off (default, as 54n). On: where a surface's bumps change faster than a pixel (fine weave, chain mail, distant");
			ImGui::Text("  normal-mapped walls), its highlight is widened just enough not to sparkle or crawl (Tokuyoshi & Kaplanyan 2019).");
			ImGui::Text("  Every PBR, vanilla and skin material, the wet film, and what reflections see. Hair, eyes and glints keep theirs.");
			ImGui::Text("  Shiny close-up surfaces may look a little less crisp. Helps shimmer on shiny fabrics, not the moire of fishnet.");
		}
		ImGui::TreePop();
	}
}

void ExtendedMaterials::LoadSettings(json& o_json)
{
	settings = o_json;
	if (o_json.is_object() && o_json.contains("SpecularAA") && o_json["SpecularAA"].is_boolean())  // (A1 item 6)
		OcclusionOwners::settings.SpecularAA = o_json["SpecularAA"].get<bool>();
}

void ExtendedMaterials::SaveSettings(json& o_json)
{
	o_json = settings;
	o_json["SpecularAA"] = OcclusionOwners::settings.SpecularAA;  // (A1 item 6)
}

void ExtendedMaterials::RestoreDefaultSettings()
{
	settings = {};
	OcclusionOwners::settings.SpecularAA = OcclusionOwners::Settings{}.SpecularAA;  // (A1 item 6)
}

bool ExtendedMaterials::HasShaderDefine(RE::BSShader::Type shaderType)
{
	switch (shaderType) {
	case RE::BSShader::Type::Lighting:
		return true;
	default:
		return false;
	}
}