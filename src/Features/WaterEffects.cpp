#include "WaterEffects.h"

#include <DDSTextureLoader.h>

#include "Features/Skylighting.h"
#include "Features/WetnessEffects.h"
#include "ShaderCache.h"
#include "State.h"
#include "Util.h"
#include "Utils/Batch39Engine.h"
#include "Utils/OcclusionOwners.h"  // (A1 item 10)
#include "Utils/WaterReflections.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	WaterEffects::Settings,
	BodyShadows,
	BodyAbsorption,
	RefractionDepth,
	StrongRipples,
	FlowMipFix,
	ShoreFoam,
	RapidsWhiteWater)

namespace
{
	// (W1) "Is it running" census of the water draws the W1 switches act on (main water passes: technique 0 = no extra lights, LOD, simple),
	// counted per second of frames by NoteWaterDraw (called from WaterReflections::OnDraw for every water draw).
	struct WaterCensus
	{
		uint32_t main = 0;       // main water surface draws
		uint32_t depth = 0;      // with measured depth (DEPTH, not vertex-alpha depth): Colour by Depth over the measured path, Shore Foam
		uint32_t refraction = 0; // with refraction (REFRACTIONS): the #3377 clamp, Colour by Depth over the refraction
		uint32_t refractionDepth = 0;  // with refraction and measured depth: Refraction: Scale by Depth
		uint32_t wading = 0;     // with the game's ripple simulation bound (WADING)
		uint32_t flowmap = 0;    // flowing water (FLOWMAP)
		uint32_t lod = 0;        // distant (LOD) water
	};
	WaterCensus g_censusCounting;
	WaterCensus g_censusShown;
	uint32_t g_censusFrame = UINT32_MAX;
	bool g_censusValid = false;

	bool EngineBool(const char* a_name, bool& a_value)
	{
		if (auto* s = RE::GetINISetting(a_name)) {
			a_value = s->data.b;
			return true;
		}
		return false;
	}
}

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

uint32_t WaterEffects::ShaderFlagBits() const
{
	if (!loaded)
		return 0;
	using namespace Batch39Engine;
	uint32_t flags = 0;
	if (settings.BodyShadows)
		flags |= ShaderFlag::W1BodyShadow;
	if (settings.BodyAbsorption)
		flags |= ShaderFlag::W1Absorption;
	if (settings.RefractionDepth)
		flags |= ShaderFlag::W1Refraction;
	if (settings.StrongRipples)
		flags |= ShaderFlag::W1Ripples;
	if (settings.FlowMipFix)
		flags |= ShaderFlag::W1FlowMip;
	if (settings.ShoreFoam)
		flags |= ShaderFlag::W1ShoreFoam;
	if (settings.RapidsWhiteWater)
		flags |= ShaderFlag::W1Rapids;
	return flags;
}

void WaterEffects::NoteWaterDraw(uint32_t a_pixelDescriptor)
{
	const uint32_t frame = globals::state->frameCount;
	if (g_censusFrame == UINT32_MAX)
		g_censusFrame = frame;
	if (frame - g_censusFrame >= 60u) {
		g_censusShown = g_censusCounting;
		g_censusCounting = {};
		g_censusFrame = frame;
		g_censusValid = true;
	}
	using F = SIE::ShaderCache::WaterShaderFlags;
	using T = SIE::ShaderCache::WaterShaderTechniques;
	const uint32_t technique = (a_pixelDescriptor >> 11) & 0xF;
	const bool lod = technique == static_cast<uint32_t>(T::Lod);
	if (!(technique == 0 || lod || technique == static_cast<uint32_t>(T::Simple)))
		return;  // extra-light passes, underwater, stencil: not touched by W1
	auto has = [&](F f) { return (a_pixelDescriptor & static_cast<uint32_t>(f)) != 0; };
	auto& c = g_censusCounting;
	++c.main;
	if (lod)
		++c.lod;
	if (has(F::Depth) && !has(F::VertexAlphaDepth))
		++c.depth;
	if (has(F::Refractions))
		++c.refraction;
	if (has(F::Refractions) && has(F::Depth) && !has(F::VertexAlphaDepth))
		++c.refractionDepth;
	if (has(F::Wading))
		++c.wading;
	if (has(F::Flowmap))
		++c.flowmap;
}

void WaterEffects::LoadSettings(json& o_json)
{
	if (o_json.is_object())
		settings = o_json;
}

void WaterEffects::SaveSettings(json& o_json)
{
	o_json = settings;
}

void WaterEffects::RestoreDefaultSettings()
{
	settings = {};
}

void WaterEffects::DrawSettings()
{
	auto& s = settings;
	const bool interior = Util::IsInterior();
	bool useRefractions = true, useDisplacements = true;
	const bool refractionsKnown = EngineBool("bUseWaterRefractions:Water", useRefractions);
	const bool displacementsKnown = EngineBool("bUseWaterDisplacements:Water", useDisplacements);
	const bool census = g_censusValid && globals::state->frameCount - g_censusFrame < 120u;
	const auto& c = g_censusShown;
	// One status line under a switch: why it does or does not act right now.
	auto status = [](bool a_running, const char* a_text) {
		if (a_running)
			ImGui::TextDisabled("  running: %s", a_text);
		else
			ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f), "  not running: %s", a_text);
	};
	auto censusText = [&](uint32_t a_count, const char* a_what) {
		static std::string text;
		text = census ? std::format("{} of {} water draws in the last second {}", a_count, c.main, a_what) : std::string("no water drawn in the last second");
		return text.c_str();
	};

	if (ImGui::TreeNodeEx("Water Body", ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::Checkbox("Water Body: Shadows and Sky Occlusion", &s.BodyShadows);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(
				"On (default): the water's own colour (not only the sun's glint on it) darkens in shadow. Water under a cliff, a bridge\n"
				"or trees loses the sunlit part of its colour, and water under cover loses some of the sky light, the way the shore\n"
				"next to it does. The shadow is taken a little way down into the water, so its edge is soft.\n"
				"Off: as in 54o (the water's colour is as bright in shadow as in sun; only the glint is shadowed).");
		if (s.BodyShadows) {
			// (W1 rework) Only from the draw census: "running" needs main water draws in the last second (not only underwater / stencil).
			if (interior)
				status(false, "indoors (no sun, no sky light)");
			else if (!census || c.main == 0)
				status(false, "no water drawn in the last second");
			else if (!globals::features::skylighting.loaded)
				status(true, censusText(c.main, "(sun shadow only: the sky occlusion needs Skylighting)"));
			else
				status(true, censusText(c.main, "(sun shadow and sky occlusion)"));
		}

		ImGui::Checkbox("Water Body: Colour by Depth", &s.BodyAbsorption);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(
				"On (default): water swallows light colour by colour, more the deeper you look into it, as real water does (red and\n"
				"yellow go first for blue water; each water type's own shallow colour sets the hue). Shallow water now tints the river bed\n"
				"from the first centimetres on instead of staying perfectly clear and then turning into a wall of colour; on average\n"
				"each water type stays as clear as before (its own fog distances are kept). Deep water ends in the water type's deep\n"
				"colour, and distant water (which has no depth) shows that same deep colour, so near and far water match better.\n"
				"Reflections keep the game's strength. With a water mod (e.g. Water Mod) its colours and distances are used as they are.\n"
				"Off: as in 54o (one shallow-to-deep colour blend, clear until a distance, then opaque).");
		if (s.BodyAbsorption) {
			// (W1 rework 2) From the draw census only: every main water draw runs it (refracting draws over their path, the others with the
			// deep colour).
			if (!census || c.main == 0)
				status(false, "no water drawn in the last second");
			else {
				static std::string absorptionText;
				absorptionText = std::format("{} water draws in the last second; {} of them see through to the bed, the rest show the deep colour", c.main, c.refraction);
				status(true, absorptionText.c_str());
			}
		}

		ImGui::Checkbox("Refraction: Scale by Depth", &s.RefractionDepth);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(
				"On (default): the wobble of what you see through the water grows with the water's depth: none at the water line, full\n"
				"from about 70 cm down. Rocks, legs and boat hulls at the shore are no longer smeared into the water around them.\n"
				"Also keeps the refraction inside the rendered picture under upscaling (official Community Shaders #3377).\n"
				"Off: as in 54o.");
		if (s.RefractionDepth) {
			// (W1 rework) The depth scaling runs only in refraction permutations with measured depth, the #3377 clamp in every refraction one.
			if (!census || c.refraction == 0)
				status(false, (refractionsKnown && !useRefractions) ? "no refracting water drawn in the last second (the game's refraction is off: bUseWaterRefractions=0)" :
				                                                       "no refracting water drawn in the last second");
			else {
				static std::string refractionText;
				refractionText = std::format("{} of {} water draws in the last second refract (clamp); depth scaling in {} of them", c.refraction, c.main, c.refractionDepth);
				status(true, refractionText.c_str());
			}
		}

		ImGui::Checkbox("Shore Foam", &s.ShoreFoam);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(
				"On (default): a thin band of foam where the water is shallowest: along the shore, around rocks and posts, around legs.\n"
				"The foam is generated in the shader (no texture), drifts with the current on rivers, and fades out in the distance.\n"
				"On fast water it gives way, because Natural Waterfalls already places foam meshes on rapids and falls.\n"
				"Off: no foam (as in 54o).");
		if (s.ShoreFoam)
			status(census && c.depth > 0, censusText(c.depth, "measure the depth"));

		ImGui::Checkbox("Rapids White Water", &s.RapidsWhiteWater);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(
				"Off (default): Natural Waterfalls / Rapid Rocks already place white-water meshes on rapids; this would add a second layer.\n"
				"On: fast-flowing river water gets drifting white water of its own (from about 3.5 m/s of the river's flow map).");
		if (s.RapidsWhiteWater)
			status(census && c.flowmap > 0, censusText(c.flowmap, "are flowing water"));
		ImGui::TreePop();
	}

	if (ImGui::TreeNodeEx("Ripples and Flow", ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::Checkbox("Ripples: Stronger, Keep Surface Detail", &s.StrongRipples);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(
				"On (default): the game's own ripple simulation (rings around wading and swimming people and animals, splashes of\n"
				"things falling in, arrows and spells that hit the water) shows twice as strongly, and the water's small waves stay\n"
				"visible on top of the rings instead of being flattened by them.\n"
				"Off: as in 54o.");
		if (s.StrongRipples) {
			if (!globals::features::wetnessEffects.loaded)
				status(false, "needs Wetness Effects (its normal reorientation is the blend this switch uses)");
			else if (!census || c.wading == 0)
				status(false, (displacementsKnown && !useDisplacements) ? "no water with the ripple simulation drawn in the last second (bUseWaterDisplacements=0)" :
				                                                          "no water with the ripple simulation drawn in the last second");
			else
				status(true, censusText(c.wading, "carry the ripple simulation"));
		}

		ImGui::Checkbox("Flowing Water: Sharp, Stable Normals", &s.FlowMipFix);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(
				"On (default): the waves on rivers and streams no longer shimmer or turn into blurry patches where the current changes\n"
				"direction (the texture detail level is now picked from the smooth, unrotated surface, official Community Shaders #2644).\n"
				"Off: as in 54o.");
		if (s.FlowMipFix)
			status(census && c.flowmap > 0, censusText(c.flowmap, "are flowing water"));
		ImGui::TreePop();
	}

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
