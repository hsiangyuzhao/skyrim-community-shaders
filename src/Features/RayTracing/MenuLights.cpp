// (53ae) R1: moved verbatim from RayTracing.cpp (no logic change); member definitions of class RayTracing.

#include "Features/RayTracing.h"
#include <bit>  // (53k) std::bit_ceil

#include "Deferred.h"
#include "Features/RayTracing/CasterFilter.h"
#include "Features/RayTracing/Wind.h"
#include "Utils/LightRegistry.h"
#include "Features/DynamicCubemaps.h"
#include "Features/ExponentialHeightFog.h"  // (49b) Particles Use RT Shadows needs its volumetric fog grid
#include "Features/GrassOptimizations.h"  // (49c) the loading-screen thread's grass uploads, the grass staging probe
#include "Features/LightLimitFix.h"  // (48g) the hit shading reads its light list
#include "Features/InteriorSun.h"    // (53h) Interior Sun cells: the reflection hits' sun ray
#include "Features/InverseSquareLighting.h"  // (53h) Brightness Fix: Lighting's attenuation follows whether ISL is loaded
#include "Features/IBL.h"           // (53o) Shading Matches Screen: Ambient as on Screen (its SH probes)
#include "Features/CloudShadows.h"  // (53o) Shading Matches Screen: Cloud Shadows
#include "Features/DynamicSnow.h"     // (53p) Shading Matches Screen: Snow
#include "Features/WetnessEffects.h"  // (53p) Shading Matches Screen: Wet Banks
#include "Features/WindowLight.h"   // (53o) Shading Matches Screen: Window Light Glass
#include "Features/Skylighting.h"    // (48g) and its probes
#include "Features/ScreenSpaceGI.h"
#include "Features/ScreenSpacePointLightShadows.h"
#include "Features/RenderDoc.h"  // (53m) RenderDoc: Keep Ray Tracing
#include "Features/ScreenSpaceRayTracing.h"
#include "Features/ScreenSpaceShadows.h"
#include "Features/Skin.h"  // (53ax) the hair pass status line (Transmission Not Cut by Shadows uses the same layer)
#include "Features/Upscaling.h"
#include "Features/RRRoute.h"  // (53ad) the global DLSS RR route
#include "Menu.h"  // (53p) Attribute Buffer: Grow With Free VRAM (DXGI budget)
#include "BuildLabel.h"  // (53z) the Ray Probe's header
#include "State.h"
#include "Utils/FrameTrace.h"
#include "Utils/PerfOptions.h"
#include "Utils/Batch39Engine.h"
#include "Utils/GpuTimers.h"
#include "Utils/LightCensus.h"
#include "Utils/WaterReflections.h"
#include "Features/RayTracing/Internal.h"
#include "Features/RayTracing/MenuCommon.h"

void RayTracing::DrawPointLightPage()
{
	ImGui::PushID("rtPointPage");
	DrawMasterHeader();
	if (ImGui::TreeNodeEx("Point Lights", ImGuiTreeNodeFlags_DefaultOpen)) {
		// (47n) Off / Low / Medium / High / Ultra / Custom (Off = PointLights false; PointQuality kept).
		{
			int pick = settings.PointLights ? std::clamp(settings.PointQuality, 0, kTierCustom) + 1 : 0;
			if (ImGui::Combo("Quality##Point", &pick, kTierNames, IM_ARRAYSIZE(kTierNames))) {
				pick = std::clamp(pick, 0, kTierCustom + 1);
				settings.PointLights = pick != 0;
				if (pick != 0)
					settings.PointQuality = pick - 1;
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Braziers, campfires, torches, candles, lanterns and the like cast ray-traced shadows (outdoors inside the traced area, and indoors).");
				ImGui::Text("  Window fill / glow lights and fill lights are left as they are.");
				if (!settings.PointLights)
					ImGui::Text("Off: point lights exactly as before. Needs Ray Tracing on.");
				else if (settings.PointQuality < kTierCustom)
					ImGui::Text("%s", kPointTiers[settings.PointQuality].tooltip);
				else
					ImGui::Text("Custom: the values under Advanced.");
				ImGui::Text("Changing a value under Advanced switches to Custom (starting from the tier shown); picking a tier keeps your Custom values.");
			}
		}
		ImGui::BeginDisabled(!settings.PointLights);
		{
			// (50b) Denoiser, stored as PointDenoiserMode 0 - 3. (53b) The list offers Penumbra v2 and DLSS RR only (Off and Penumbra removed:
			// a saved one loads as Penumbra v2; Penumbra stays v2's internal fallback). (53ad) DLSS RR is the global route.
			SyncRRRoute();
			const char* kPointDenoisers[2] = { "Penumbra v2", "DLSS RR" };
			int pick = settings.PointDenoiser == kPointRR ? 1 : 0;
			if (Upscaling::RRCombo("Denoiser##Point", &pick, kPointDenoisers, IM_ARRAYSIZE(kPointDenoisers), 1)) {
				const int previous = settings.PointDenoiser;
				settings.PointDenoiser = pick == 1 ? kPointRR : kPointV2;
				OnDenoiserPicked(true, previous);
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("How the grainy point-light shadows (one ray per light and pixel) are cleaned up.");
				ImGui::Text("  Penumbra v2 (default): knows how many frames each pixel has gathered. Where a shadow just appeared or changed it blurs");
				ImGui::Text("    wider (never wider than the real soft edge: contact shadows stay sharp) and catches up within a few frames, so no");
				ImGui::Text("    black / white specks.");
				ImGui::Text("  DLSS RR: nothing of ours; DLSS Ray Reconstruction cleans the raw rays. One switch for everything (the same as");
				ImGui::Text("    Upscaling > Ray Reconstruction): picking it here switches RR on and the sun's shadows and the SSRT reflections go to RR");
				ImGui::Text("    too; picking Penumbra v2 here switches RR off and the others return to the denoiser they had before RR. While RR cannot");
				ImGui::Text("    run, Penumbra v2 is used. Smoke and other lit effects keep a cheap filtered copy (not the raw rays).");
				ImGui::Text("RT ambient occlusion always keeps its own denoiser (it darkens the ambient light: it must be filtered in the same frame).");
			}
			if (settings.PointDenoiser == kPointRR && !UpscalingRRActive()) {
				const char* why = globals::features::upscaling.RRNotRunningReason();
				ImGui::PushStyleColor(ImGuiCol_Text, ImVec4{ 1.0f, 0.85f, 0.3f, 1.0f });
				ImGui::TextWrapped("Ray Reconstruction is not running: %s The point-light shadows use Penumbra v2 until it does.", why ? why : "Upscaling is off.");
				ImGui::PopStyleColor();
			}
			if (pointV2Failed)
				ImGui::TextColored({ 1.0f, 0.4f, 0.3f, 1.0f }, "Penumbra v2 / DLSS RR could not start this session (see the log): Penumbra is used.");
			// (53b) Fixed on (switches removed, keys ignored): (50b) Blue-Noise Sampling, (50e) RR: White-Noise Sampling, (50e) Moving Characters:
			// Clean Shadow History, (50g) Penumbra v2: Precise Surface Match, (50i) Penumbra v2: Short-History Fill (at the user's on).
			if (backend.PointBlueNoiseFailed())
				ImGui::TextDisabled("Blue-noise sampling: its texture could not be loaded this session (the 50a pattern is used).");
			if (pointV2CleanFailed)
				ImGui::TextDisabled("Penumbra v2: Clean Shadow History did not compile this session: Penumbra v2 runs without it.");
			if (pointV2MatchFailed)
				ImGui::TextDisabled("Penumbra v2: Precise Surface Match did not compile this session: Penumbra v2 runs without it.");
			// (50p) Fixed on (switch removed): (50i) Penumbra v2: History Clamp From Filtered Neighbourhood.
			if (pointV2StabFailed)
				ImGui::TextDisabled("Penumbra v2: its history clamp (shader or textures) failed this session: Penumbra v2 runs without it.");
			if (pointV2FillFailed)
				ImGui::TextDisabled("Penumbra v2: Short-History Fill (shader or textures) failed this session: Penumbra v2 runs without it.");
			// (50p) Fixed on (switches removed): (50k) Window Beams: No Soft Hand-Off; (50n) Steady Light Selection (CPU) and Memoryless Per-Pixel
			// Choice (GPU).
			// (50r) Fixed on (switch removed): (50n) Remainder Ray (Ratio Estimator).
			if (pointRemFailed)
				ImGui::TextDisabled("Remainder Ray: its shader or textures failed this session (see the log): it is off.");
			// (50p) (50l) Steady Light Range, Stable Light Choice: Same Surface Only and Keep Light Choice Through Turns removed.
		}
		ImGui::SliderFloat("Light Size", &settings.PointLightsSize, 0.0f, 32.0f, "%.1f units");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("Radius of the flame the rays aim at: larger = softer shadow edges (a little grainier before the clean-up). 0 = hard edges.");

		ImGui::SeparatorText("Indoors");
		ImGui::Checkbox("Indoors Too", &settings.PointLightsInteriors);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On (default): inside houses, inns, castles and dungeons the room itself (walls, furniture, clutter, people) is captured");
			ImGui::Text("  when you come in (behind the loading screen) and the lights cast ray-traced shadows there too.");
			ImGui::Text("Off: indoors the lights' shadows are exactly as before (RT Ambient Occlusion has its own Indoors Too).");
		}
		ImGui::BeginDisabled(!settings.PointLightsInteriors);  // (53b) Window Light Beams fixed on
		ImGui::SliderFloat("Window Beam Softness", &settings.PointLightsBeamSoftness, 0.0f, 3.0f, "%.2f deg", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("How wide the sun looks through the window (degrees, like the sun's own size): soft edges on the beam's window pattern,");
			ImGui::Text("  growing with the distance to the window frame. 0 = hard, grainy pattern.");
			ImGui::Text("With Softness From the Opening on, this is only the least softness: beams through a plain opening use the opening's size.");
		}
		// (53am)
		ImGui::Checkbox("Window Beams: Softness From the Opening", &settings.PointBeamOpening);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Each window beam's opening (the roof hole or window the light comes through) is measured once when you enter, and the");
			ImGui::Text("  beam's shadows are as soft as that opening looks from each spot: softest right under a large opening, sharper near");
			ImGui::Text("  the walls and under small windows (the sky seen through the opening is the light source). The slider above stays the");
			ImGui::Text("  least softness. Windows with a lattice / pattern mask keep the slider so the pattern stays sharp; where no opening");
			ImGui::Text("  is found the slider is used too. F11 > Ray Tracing > Point Light Shadows > Point Lights > Diagnostics lists each beam.");
			ImGui::Text("Off: 53ai (every beam uses the slider).");
		}
		// (48a) Window Beams: Smooth Edges: (48o) fixed on (no switch).
		// (53r) Window Light: No Patches on Bodies.
		ImGui::Checkbox("Window Light: No Patches on Bodies", &settings.PointBodyBeam);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On a character's skin, sunlight through a window fades smoothly into the shadow side, following the body's round shape,");
			ImGui::Text("  instead of breaking into dark and lit patches where the skin turns away from the window. The character's own body");
			ImGui::Text("  no longer shades the side turned away; other people and the room still cast shadows on it.");
			ImGui::Text("Walls, floors and furniture are unchanged. Needs Subsurface Scattering on (it tells which pixels are skin).");
			ImGui::Text("Off: 53q.");
		}
		// (53t) Item 3.
		ImGui::BeginDisabled(!settings.PointBodyBeam);
		ImGui::Indent();
		ImGui::Checkbox("Window Light on Skin: No Ray-less Dark Side", &settings.PointBodyNoBack);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("The side of the skin turned away from the window is no longer darkened by a guess made from the screen's depth (it");
			ImGui::Text("  left fine vertical stripes, e.g. under the buttocks, even with no ray-traced body). That side is shaded by the lighting");
			ImGui::Text("  itself (its normal and the skin's soft light); real shadows there come from the rays: other people and the room still");
			ImGui::Text("  block them, the body's own inside does not.");
			ImGui::Text("Off: 53s.");
		}
		ImGui::Unindent();
		ImGui::EndDisabled();
		// (53ax) TracePointLightsCS SlotRay aimLamp (Params.w kParamAimOwnLamp). A diagnostic hypothesis: default off.
		ImGui::Checkbox("Direct Fills: Body Shadows Follow the Lamp", &settings.PointDirectFillFollowLamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Some interiors have a strong fill light aimed at a window spot (e.g. the Dawnguard hall's 'FarmInteriorSunLight01'): its");
			ImGui::Text("  shadow rays go up to the window while its light is shaded from the lamp in front. A character's own body now shadows");
			ImGui::Text("  itself toward the lamp (the direction the light is shaded from), so its self-shadows match its lighting; the room and");
			ImGui::Text("  other people still shadow toward the window. Off: 53ax default (the own body toward the window too).");
		}
		ImGui::EndDisabled();
		if (!interiorOffReason.empty()) {
			RtErrorLine("Indoors was switched off automatically", interiorOffReason);
			// The saved setting stays on (the next session tries again); Retry tries now.
			if (interiorAutoOff && ImGui::SmallButton("Retry Indoors"))
				interiorRequested = false;
		}

		ImGui::SeparatorText("Which Lights");
		{
			// (47q) Tier knobs (the values in effect; an edit switches to Custom, seeded from the tier shown). Torches carried by other
			// characters are always ray traced.
			const PointTierParams cur = ResolvePointTier();
			bool player = cur.player, effects = cur.effects;
			bool changed = ImGui::Checkbox("Player Lights Cast RT Shadows", &player);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("The torch in your hand, Quick Light's light and light spells on you cast ray-traced shadows (Medium and above).");
				ImGui::Text("  Off (Low): they keep the old shadows.");
			}
			changed |= ImGui::Checkbox("Spell / Effect Lights Cast RT Shadows", &effects);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Lights of spells and effects that belong to nobody (Magelight on a wall, fire bolts in flight) cast ray-traced");
				ImGui::Text("  shadows (High and Ultra). Off (Low, Medium): they keep the old shadows.");
				ImGui::Text("Torches carried by other characters always cast ray-traced shadows.");
			}
			if (changed) {
				if (settings.PointQuality != kTierCustom) {
					CopyPointTierToCustom(settings.PointQuality);
					settings.PointQuality = kTierCustom;
				}
				settings.PointLightsPlayer = player;
				settings.PointLightsEffects = effects;
			}
		}
		// (S2.2 C2) Classify Lights During Loading (saved in the "Light Registry" block; also on Light Limit Fix's page without Ray Tracing).
		ImGui::Checkbox("Classify Lights During Loading", &Util::LightRegistry::Get().ClassifyDuringLoading());
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Governs both Ray Tracing and Light Limit Fix. Every light of a new place is identified (fixture, window beam, carried");
			ImGui::Text("  torch, spell ...) behind the loading screen, and lights streaming in outdoors within a small per-frame time budget, nearest");
			ImGui::Text("  first. So window beams, aimed window fills and steady flicker positions are ready at the first frame instead of appearing");
			ImGui::Text("  over the first frames, and carried / spell lights never wait in Lights Fade In and Out.");
			ImGui::Text("Off: as before (each feature identifies a few new lights per frame after you arrive).");
		}
		// (53p) Part A.
		ImGui::Checkbox("Lights Without a Visible Flame: Give to Nearby Fires", &settings.PointGiveToFires);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("A placed light with no flame of its own (a vanilla camp-fire / farmhouse light next to a brazier) casts its shadows from the");
			ImGui::Text("  real fire(s) within 320 units instead of from a large soft disc in the air: its light is shared between up to two fires,");
			ImGui::Text("  the nearer one getting more. Fires coming or going fade the shadow over (no jump). No fire near: the soft disc as before.");
			ImGui::Text("Off: 53o (every such light is a soft disc of its own).");
		}
		// (53u) Smooth Hand-overs (indented under Give to Nearby Fires; off = 53t).
		ImGui::BeginDisabled(!settings.PointGiveToFires);
		ImGui::Indent();
		ImGui::Checkbox("Give to Nearby Fires: Smooth Hand-overs", &settings.PointGiveSmooth);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Such a light never lights up for a moment when its shadow moves from one fire to another: it moves its shadow to a fire");
			ImGui::Text("  only once that fire's own traced shadow has fully faded in, a little at a time, and keeps a fire that stops being traced");
			ImGui::Text("  until that fire's shadow has faded out. A fire it used recently gets its place back first, so walking about never swaps");
			ImGui::Text("  two fires back and forth. (Before, it read a new fire's shadow at once while that shadow was still fading in from nothing:");
			ImGui::Text("  the wall it should shade lit up, then darkened again.)");
			ImGui::Text("Off: 53t.");
		}
		ImGui::Unindent();
		ImGui::EndDisabled();
		ImGui::BeginDisabled(!settings.PointLightsInteriors);
		ImGui::Checkbox("Window Fill Lights: Trace Soft", &settings.PointWindowFill);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Indoors: the lights a window spreads into the room (e.g. Window Shadows Ultimate's dome light in the Blue Palace) cast");
			ImGui::Text("  ray-traced soft shadows, sized from the light (its Inverse Square size / radius). Before, only the screen-space shadows");
			ImGui::Text("  shaded them. They compete with candles and fires for each pixel's traced lights (see Diagnostics: displaced).");
			ImGui::Text("Off: 53o (window fill lights untraced). Plain bounce / ambient fill lights stay untraced either way.");
		}
		ImGui::BeginDisabled(!settings.PointWindowFill);
		ImGui::Indent();
		ImGui::SliderFloat("Window Fill Shadow Strength", &settings.PointWindowFillStrength, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("1 = full shadow, lower = lighter shadow (steps of 1/7), 0 = not traced at all.");
		// (53s) Only Strong Ones / Window Fills After Candles (each off = 53r).
		ImGui::Checkbox("Window Fill Lights: Only Strong Ones", &settings.PointWindowFillStrong);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Only the strong window lights are ray traced (the Blue Palace's dome light: bright and far-reaching); the many small window");
			ImGui::Text("  lights stay untraced, as with Trace Soft off (they cost about half the point-light rays there and shadowed almost nothing).");
			ImGui::Text("  The choice uses the light's own brightness and reach, decided once and held, so a light near the line never flips.");
			ImGui::Text("Off: 53r (every window fill light traced).");
		}
		ImGui::Checkbox("Window Fills After Candles", &settings.PointWindowFillAfter);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("A window light never takes a candle's or fire's place among the traced lights: window lights only use the room left");
			ImGui::Text("  after every other light. Before, a bright window light far away could push a nearby candelabra out of the list, and its");
			ImGui::Text("  shadow on the wall vanished until you walked closer. Up to 4 window lights left over then use spare slots above Max Lights");
			ImGui::Text("  (when the limit of 60 is not reached), so the strong ones keep their traced shadow without taking a candle's place.");
			ImGui::Text("Off: 53r.");
		}
		ImGui::Unindent();
		ImGui::EndDisabled();
		ImGui::EndDisabled();
		// (53r) Lamp Light: No Patches on Bodies.
		ImGui::Checkbox("Lamp Light: No Patches on Bodies", &settings.PointBodyLamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On a character's skin, candles, torches and fires beside or behind the body light it evenly up to the shadow side:");
			ImGui::Text("  the same lights are ray traced over the whole body (no hard line where one part switches to the old shadow), and");
			ImGui::Text("  the body's own shape no longer cuts dark islands into the softly lit side. Other people and the room still cast shadows.");
			ImGui::Text("Works with Characters on Ray traced or Shadow map. Needs Subsurface Scattering on (it tells which pixels are skin).");
			ImGui::Text("Off: 53q.");
		}
		// (53t) Items 1, 2, 4: inside the two No Patches on Bodies switches (window light and lamp light alike).
		ImGui::BeginDisabled(!settings.PointBodyBeam && !settings.PointBodyLamp);
		ImGui::Indent();
		ImGui::Checkbox("Own Body: Only Outside Hits Shadow", &settings.PointBodySide);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("A ray from a character's skin that meets the same character's body from outside always casts a full shadow, whatever");
			ImGui::Text("  way the skin faces: the chin's shadow on the neck and the breasts' shadow on the belly under a light from above come back.");
			ImGui::Text("  A ray that is only leaving the body it started into (the shadow side) is ignored: the lighting shades that side.");
			ImGui::Text("Off: 53s (the own body's shadow faded by how much the skin faces the light).");
		}
		// (53v) Replaces 53t's "Own Body: No Facet Edges at the Terminator".
		ImGui::Checkbox("Own Body: Smooth-Surface Ray Start", &settings.PointBodySmooth);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("The ray-traced body is made of flat triangles while the skin is shaded smooth. The body's own shadow rays now start on");
			ImGui::Text("  the smooth skin (worked out from the mesh's own vertex normals), not on the flat triangle: no notches or ragged patches");
			ImGui::Text("  along the shadow edge, no blocky patches on the backs of the thighs, and the chin, breast and arm shadows stay, right");
			ImGui::Text("  up to the contact. Needs Characters on Ray traced in Objects in Ray Tracing.");
			ImGui::Text("Off: 53u with the old 'No Facet Edges at the Terminator' off.");
		}
		ImGui::Checkbox("No Shadow Ghost Next to Bodies", &settings.PointBodyOnBody);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("The body rules above only act on the body itself: a wall right behind a character no longer takes them, so the band");
			ImGui::Text("  that followed her outline on the wall as she walked past (her shadow missing there) is gone.");
			ImGui::Text("Off: 53u.");
		}
		// (53af) D.
		ImGui::Checkbox("Skin Mark: Checked Against Last Frame", &settings.PointBodyMarkCheck);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Which pixels are skin is carried over from the last frame. Before, when the camera started or stopped moving fast, the");
			ImGui::Text("  guess of where each pixel came from was off by many pixels for one frame, and hair at the fringe was taken for skin:");
			ImGui::Text("  the hair shadow on the face jumped for one frame. Now each pixel is checked against last frame's depth first.");
			ImGui::Text("  Also used by the sun's own-body rule.");
			ImGui::Text("Off: 53ae.");
		}
		ImGui::Checkbox("Hair and Clothing: Same as Skin", &settings.PointBodyCloth);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Hair, clothing and armour get the two rules above and no longer take dark patches from the screen's depth where they");
			ImGui::Text("  turn away from the light. With Characters on Ray traced the ray-traced body tells which pixels belong to a person;");
			ImGui::Text("  with Shadow map the switch below does.");
			ImGui::Text("Off: 53s.");
		}
		// (53w) The actor mark in the G-buffer masks.
		ImGui::BeginDisabled(!settings.PointBodyCloth);
		ImGui::Indent();
		ImGui::Checkbox("Works With Characters on Shadow Map", &settings.PointBodyClothMark);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("The screen remembers which pixels belong to a person (hair, clothing, armour), so the rule above also works with");
			ImGui::Text("  Characters on Shadow map: no dark patches on hair and clothes where they turn away from a candle or window light.");
			ImGui::Text("  With Characters on Ray traced nothing changes.");
			ImGui::Text("Off: 53v (with Shadow map hair and clothes keep those patches).");
		}
		ImGui::Unindent();
		ImGui::EndDisabled();
		ImGui::Unindent();
		ImGui::EndDisabled();
		// (53ac) The shared Visibility rules (Shaders/Visibility.hlsli): the master for an in-game A/B, its point items, water; the sun item is on
		// the Sun Shadows page, the overlay item in Objects in Ray Tracing > Characters.
		ImGui::Checkbox("Reference Rules (Debug)", &settings.VisReferenceRules);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("One set of rules for how a character shadows itself, shared by the sun and the point lights (53ac). Every item below,");
			ImGui::Text("  'Sun: Own Body From the Smooth Surface' on the Sun Shadows page and 'Skin Overlay Layers: Not Traced' under Characters");
			ImGui::Text("  follow this switch. Turn it off for a quick before / after look.");
			ImGui::Text("Off: 53aa.");
		}
		ImGui::BeginDisabled(!settings.VisReferenceRules);
		ImGui::Indent();
		// (53az) Visibility.hlsli kVisAz* (point lights, the sun and the hair pass; character cut-outs only). Alphabetical position in this group.
		ImGui::Checkbox("Cut-outs Without Readable Alpha: Partly Transparent", &settings.VisAzUnreadable);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("A character's hair card or see-through clothing whose texture cannot be read at the spot a shadow ray meets it no longer");
			ImGui::Text("  blocks like a solid plate: hair lets half the light through (times Hair Shadow Density), clothing as its Shadow Strength");
			ImGui::Text("  says. Walls, windows and plants keep the old rule. How often it happens is shown under 'Hair: Own Shadow Rays'; the");
			ImGui::Text("  shapes whose alpha could not be set up at all are named once each in CommunityShaders.log ('alpha unreadable').");
		}
		ImGui::Checkbox("Cut-outs: No Solid Cards Past the Layer Limit", &settings.VisAzBudget);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("A shadow ray tests at most 24 - 32 see-through layers (hair cards, lace) at full detail. Past that, the next layer it met");
			ImGui::Text("  used to block it completely -- one whole hair card acting as a solid plate, which cast straight-edged dark patches on");
			ImGui::Text("  dense hair (and on the wall behind it). Now the remaining layers let light through by their average coverage instead.");
			ImGui::Text("  Character cut-outs only; plants and windows keep the old rule.");
		}
		// (53ay) Visibility.hlsli kVisAy* (point lights and the sun; Params.y >> 10). Alphabetical position in this group; sub-switches alphabetical.
		ImGui::Checkbox("Own Body Shadows: 53ay Rules", &settings.VisAy);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("New rules for how a character's body shadows itself (point lights and the sun), as one switch for a quick before / after.");
			ImGui::Text("  Aimed at the comb-like teeth on thighs and shins, the bright streaks at the ankles and the bright crescent under the");
			ImGui::Text("  breasts when a light comes from straight above, the bright spots beside the nose / under the breast by a fireplace,");
			ImGui::Text("  the lit forehead for a frame on a fast turn and the ragged back shadow when you start to walk.");
			ImGui::Text("Off: 53ax (each item below off too).");
		}
		ImGui::BeginDisabled(!settings.VisAy);
		ImGui::Indent();
		ImGui::Checkbox("Body Probe: Only at the Pixel", &settings.VisAyProbeWindow);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("The short test that finds which part of the body a pixel is on now only looks right at the pixel, so a part in front of it");
			ImGui::Text("  (the breast above the fold under it) can no longer make the test fail and drop the pixel to the old, leaky rules.");
		}
		ImGui::Checkbox("Exit Hits Always Shadow", &settings.VisAyExit);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("A shadow ray that passes through a part of the body always counts as blocked, also where only the point it leaves the");
			ImGui::Text("  body by was found. Before, such a hit was weakened by how the skin faced the light, so a light grazing the nose or the");
			ImGui::Text("  breast shone through them (the bright spots by the fireplace, the crescent under the breast).");
		}
		ImGui::Checkbox("Receiver Found This Frame", &settings.VisAyThisFrame);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Whether a pixel is on a character's body is now also decided from this frame's ray-traced body, not only from last frame's");
			ImGui::Text("  picture moved to this frame (which drops out for a frame when you start to walk, turn fast, or at hair edges: the lit");
			ImGui::Text("  forehead, the ragged back shadow). Pixels showing a hair card or lace keep their own rules.");
		}
		ImGui::Checkbox("Self by Triangle, Not Distance", &settings.VisAySelfId);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("A body pixel whose smooth-surface data is missing no longer skips everything on its own body within 2 - 6 units of the");
			ImGui::Text("  ray start (which let real parts like the upper-thigh bulge through); only the triangle it lies on is skipped.");
		}
		ImGui::Checkbox("Smooth Surface Decides Near the Skin (Hanika)", &settings.VisAyHorizon);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Where the light grazes the skin, the shadow edge follows the smooth surface the lighting uses, not the game's coarse");
			ImGui::Text("  triangles: light below the skin's smooth tangent is blocked by the body itself, light above it is tested from the smooth");
			ImGui::Text("  surface (Hanika 2021, 'Hacking the Shadow Terminator'). Every shadow ray of a body pixel starts from that surface and");
			ImGui::Text("  uses its smooth normal, so whole triangles no longer flip lit / dark together (the cells in Point Lights: Raw Rays).");
		}
		{
			const auto& as = backend.GetStats();
			const std::uint32_t word = settings.AyWord();
			ImGui::TextDisabled("Status: %s; point lights: %s body pixels per frame, %s of them found this frame only", word ? "running" : "off (53ax rules)",
				as.ayBodyPixelsPerFrame >= 0 ? std::format("{}", as.ayBodyPixelsPerFrame).c_str() : "?",
				as.ayAddedPixelsPerFrame >= 0 ? std::format("{}", as.ayAddedPixelsPerFrame).c_str() : "?");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("The point lights' body rules need 'Window Light: No Patches on Bodies' or 'Lamp Light: No Patches on Bodies'; the sun's");
				ImGui::Text("  need 'Sun: Own Body From the Smooth Surface' (Sun Shadows page). 'found this frame only' counts the pixels the old");
				ImGui::Text("  skin mark missed this frame (it should rise while you walk or turn).");
			}
		}
		ImGui::Unindent();
		ImGui::EndDisabled();
		ImGui::BeginDisabled(!settings.PointBodyBeam && !settings.PointBodyLamp);
		ImGui::Checkbox("Own Body: Tested Below the Smooth Surface Too", &settings.VisNoGate);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("The side of the body turned away from a lamp is shadowed by the body itself: its own-body ray now runs for every");
			ImGui::Text("  sample, not only where the smooth skin still faces the light. Before, those samples were left out and came out lit:");
			ImGui::Text("  the neck band, the patches under the breasts, the odd diamond on the belly.");
			ImGui::Text("Off: 53aa.");
		}
		ImGui::Checkbox("Own Body: Receiving Triangle by Its Side", &settings.VisOwnTriSide);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("The skin triangle a ray starts from shadows it when the ray goes into the body through it (the light is behind the skin),");
			ImGui::Text("  and is skipped when the light is in front of it. Before, it was always skipped. Also used by the sun.");
			ImGui::Text("Off: 53aa.");
		}
		// (53ai) The character self-shadow terminator (shared by the sun and the point lights).
		ImGui::Checkbox("Own Body: Facet-Scale Hits Ignored", &settings.VisNearRelease);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Where the skin turns away from a light, the game's coarse face and body mesh used to shadow itself with its own");
			ImGui::Text("  neighbouring triangles: notched, jagged shadow edges on cheeks, under the nose, on the neck and the belly. A shadow");
			ImGui::Text("  ray that meets the same stretch of skin again within about a unit is now let through. Real folds (under the breasts,");
			ImGui::Text("  the jaw over the neck, an arm against the body) still shadow: there the skin met faces back toward the pixel.");
			ImGui::Text("  Also used by the sun. In Characters: Shadow Blockers the let-through hits show as light-green stripes.");
			ImGui::Text("Off: 53af.");
		}
		ImGui::Checkbox("Own Body: Shading Offset", &settings.VisShadingOffset);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Blender Cycles' 'Shading Offset' for the shadow terminator: the light on skin fades out a little before the skin turns");
			ImGui::Text("  fully away from it, so the coarse mesh's own shadow edge falls where the light is already gone. Hides the remaining");
			ImGui::Text("  notches, but every lit character gets a little darker where the light hits at a slant (about 4 - 15 % less light on");
			ImGui::Text("  the skin, measured offline). Also used by the sun (not with the SIGMA denoiser).");
			ImGui::Text("Off: 53af.");
		}
		ImGui::Checkbox("Own Hair Casts Like Any Caster", &settings.VisHairCaster);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("A character's own hair (and other cut-out parts) shadows her face and body like anything else: the fringe shadows the");
			ImGui::Text("  forehead and eyes under a lamp. Before, the own hair was skipped within 2 - 6 units and faded by how the skin faced.");
			ImGui::Text("  Needs Hair on Ray traced. Also used by the sun.");
			ImGui::Text("Off: 53aa.");
		}
		// (53af) A. / B. / C. under the hair-caster rule (shared by the sun and the point lights).
		ImGui::BeginDisabled(!settings.VisHairCaster);
		ImGui::Indent();
		ImGui::Checkbox("Own Hair: Not on the Pixel's Own Card", &settings.VisHairOnCard);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("A pixel that shows a hair strand lying over the skin (the skin found more than half a unit behind it) is not treated as");
			ImGui::Text("  skin by the rule above: its own strand no longer shadows it from the inside. Removes most of the one-frame hair shadow");
			ImGui::Text("  that grows over the face when the camera starts or stops zooming.");
			ImGui::Text("Off: 53ae.");
		}
		ImGui::Checkbox("Own Hair: Hair Parts Only", &settings.VisHairOnly);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("The rule above is for hair only (the parts the Per Shape list calls hair). Other cut-out parts of the character (lace,");
			ImGui::Text("  see-through clothing) shadow the body as before 53ac: a sheer bodysuit no longer turns the skin under it black on the");
			ImGui::Text("  side facing the light.");
			ImGui::Text("Off: 53ae.");
		}
		ImGui::BeginDisabled(settings.VisHairDensityOn);  // (53al) folded into Hair Shadow Density (density 1 = this)
		ImGui::Checkbox("Own Hair: Partial Transmission", &settings.VisHairStochastic);
		ImGui::EndDisabled();
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Thin and faint strands let part of the light through instead of being all-or-nothing: each ray lets a strand through");
			ImGui::Text("  with a chance set by how see-through it is, and the shadow filter averages that into a soft hair shadow. Aimed at the");
			ImGui::Text("  forehead under the bangs flickering between solid and striped. In Characters: Shadow Blockers thin strands now");
			ImGui::Text("  look speckled frame to frame (that is the averaging at work).");
			ImGui::Text("  While Hair Shadow Density is on this is part of it (greyed out).");
			ImGui::Text("Off: 53ae.");
		}
		ImGui::Unindent();
		ImGui::EndDisabled();
		ImGui::EndDisabled();
		// (53al) Partial occlusion by thin see-through layers (shared by the sun and the point lights).
		ImGui::Checkbox("Hair Shadow Density", &settings.VisHairDensityOn);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Hair lets part of the light through, layer by layer: each layer of hair a shadow ray crosses (her own hair and other");
			ImGui::Text("  people's) stops 'density x how much of it is strands' of the light. A thin fringe edge casts a faint shadow, three");
			ImGui::Text("  stacked layers nearly a full one. The slider below sets the density (1 = as before, Unreal Engine's default; lower =");
			ImGui::Text("  lighter hair shadows). Includes 'Own Hair: Partial Transmission' (greyed out while this is on). Also used by the sun.");
			ImGui::Text("Off: 53ai.");
		}
		ImGui::BeginDisabled(!settings.VisHairDensityOn);
		ImGui::Indent();
		ImGui::SliderFloat("Hair Shadow Density##VisHairDensity", &settings.VisHairDensity, 0.0f, 1.0f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("How much light one layer of hair stops where it is fully strands. 1: every strand stops all of it (as before).");
			ImGui::Text("  0.5: a single layer lets half through, two layers a quarter, three an eighth.");
		}
		ImGui::Unindent();
		ImGui::EndDisabled();
		ImGui::Checkbox("Own Clothing Cut-outs: Average Coverage", &settings.VisClothCoverage);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Fishnet, lace and other see-through clothing drawn as a cut-out texture shadow the wearer by how much of the area is");
			ImGui::Text("  thread (the texture's average over the size of a pixel), instead of hit-or-miss on threads thinner than a pixel,");
			ImGui::Text("  which the shadow filter turned into blotchy patches on the arms and body. Only the wearer's own clothing; windows,");
			ImGui::Text("  fences and other people keep their sharp cut-outs. Also used by the sun.");
			ImGui::Text("Off: 53ai.");
		}
		// (53ax) The fraction of the coverage that blocks (Visibility.hlsli VisClothBlocks: coverage x strength).
		ImGui::BeginDisabled(!settings.VisClothCoverage);
		ImGui::Indent();
		ImGui::SliderFloat("Own Clothing Cut-outs: Shadow Strength", &settings.VisClothStrength, 0.0f, 1.0f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("How dark the shadow of see-through clothing (fishnet, lace, a sheer bodysuit) is on the skin under it: 1 = as dark as");
			ImGui::Text("  the share of the area that is thread (as 53al), 0.5 = half of that, 0 = no shadow from it. Point lights and the sun.");
			ImGui::Text("53ax: point lights no longer decide thread-or-gap per ray (that was the 0 / 1 noise under a sheer bodysuit): each ray");
			ImGui::Text("  now loses exactly that share of its light (Diagnostics > 'Clothing and Hair Shadows: Stochastic (Old)' brings the");
			ImGui::Text("  per-ray decision back for comparison). The sun still decides per ray (its shadow filter needs lit or shadowed).");
		}
		ImGui::Unindent();
		ImGui::EndDisabled();
		ImGui::Checkbox("Other Actors: No Character TMin", &settings.VisOtherNoTMin);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Two characters touching (a hug, a hand on a shoulder, someone standing right against you) shadow each other at the");
			ImGui::Text("  contact. The first 2 - 6 units of each shadow ray used to skip every character -- a guard meant only against a");
			ImGui::Text("  character shadowing her own skin with her coarse ray-tracing mesh. Now only the character the pixel belongs to keeps");
			ImGui::Text("  that guard; the floor under someone's feet and a wall they lean on keep none. Also used by the sun.");
			ImGui::Text("Off: 53al2.");
		}
		ImGui::Checkbox("Water: Characters Shadow From the Surface", &settings.VisWaterTMin0);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Point-light shadows on water: a character standing in the water shadows it right up to the legs (the first 6 units of");
			ImGui::Text("  each ray used to skip characters, a rule meant only for a character's own skin).");
			ImGui::Text("Off: 53aa.");
		}
		ImGui::Unindent();
		ImGui::EndDisabled();
		ImGui::Checkbox("Hair and See-through Surfaces: Own RT Shadow Only", &settings.PointOwnRtOnly);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Hair, glass and other surfaces drawn after the depth pre-pass take the ray-traced point-light / sun shadow only where they");
			ImGui::Text("  are the traced surface themselves, so hair lying on the back no longer copies the body's shadow (the band of head");
			ImGui::Text("  shadow on the back hair). Elsewhere they keep the old shadow-map / screen-space path.");
			ImGui::Text("Off: 53o (accepted within 2 %% + 4 units of the surface behind).");
		}
		// (53w) Lighting.hlsl: RTPointShadows::Nearby (points) and the 47h block (sun).
		ImGui::BeginDisabled(!settings.PointOwnRtOnly);
		ImGui::Indent();
		ImGui::Checkbox("Hair and Eyes: Shadow of the Surface Just Behind", &settings.PointOwnRtNearby);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Eyes and hair are drawn after the ray-traced surfaces, so they have no traced shadow of their own. They now take the");
			ImGui::Text("  shadow of the skin, scalp or body right behind them (within 12 units, fully within 4), using the most lit spot around");
			ImGui::Text("  it: eyes and hair no longer glow in the shadow of an arch, a wall or the head (candles and other lights without a game");
			ImGui::Text("  shadow map, and the sun), and the band of head shadow on long back hair does not come back. Lights with a game shadow");
			ImGui::Text("  map keep it as before. Glass right in front of a lit or shadowed surface takes that surface's shadow too.");
			ImGui::Text("Off: 53v (no shadow from those lights; the sun from its shadow map only).");
		}
		ImGui::Unindent();
		ImGui::EndDisabled();
		// (53aj) TraceHairCS (Backend::RecordHairPass), Lighting t56.
		ImGui::Checkbox("Hair: Own Shadow Rays", &settings.HairOwnRays);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("The hair you see traces its own point-light and sun shadow rays, from the hair itself instead of borrowing the shadow of the");
			ImGui::Text("  skin or back behind it: long back hair is no longer darkened by the body's own shadow, while other hair strands and the head");
			ImGui::Text("  still shadow it. Needs Characters and Hair set to Ray traced. Where it has no answer (hair behind other hair, more than 4");
			ImGui::Text("  lights on a pixel), the rule above is used as before. Costs a little GPU time when hair fills much of the screen.");
			ImGui::Text("Off: 53ag.");
		}
		// (53ax) Whether the hair pass runs (53aj never created its layer: R32G32_UINT is not shareable with D3D12).
		{
			const auto& skinFeature = globals::features::skin;
			const bool trans = skinFeature.loaded && skinFeature.settings.EnableSkin && skinFeature.settings.UseSSS && skinFeature.settings.TransmissionUnshadowed;
			if (settings.HairOwnRays || trans) {
				ImGui::Indent();
				const bool bad = hairStatus.starts_with("NOT") || hairStatus.starts_with("not");
				ImGui::TextColored(bad ? ImVec4(1.0f, 0.55f, 0.35f, 1.0f) : ImVec4(0.6f, 0.9f, 0.6f, 1.0f), "Status: %s%s", hairStatus.empty() ? "not started yet" : hairStatus.c_str(),
					hairStatus.starts_with("running") ? (backend.HairRecordedLastFrame() ? " (traced last frame)" : " (not traced last frame)") : "");
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("Shows whether the hair pass of 'Hair: Own Shadow Rays' (and Advanced Skin's 'Transmission Not Cut by Shadows', which");
					ImGui::Text("  uses the same layer) actually runs, and if not, why. 'waiting' only means there was nothing to trace this frame.");
				}
				// (53az) RayCounter words 12 - 14 (per frame).
				{
					const auto& zs = backend.GetStats();
					auto num = [](std::int64_t a_v) { return a_v >= 0 ? std::format("{}", a_v) : std::string("?"); };
					ImGui::TextDisabled("Per frame: %s hair rays and %s point-light samples past the layer limit; %s cut-out hits with unreadable alpha",
						num(zs.azHairBudgetRaysPerFrame).c_str(), num(zs.azPointBudgetPerFrame).c_str(), num(zs.azUnreadablePerFrame).c_str());
					if (auto _tt = Util::HoverTooltipWrapper()) {
						ImGui::Text("Layer limit: shadow rays that crossed more see-through layers than are tested in full (before 53az the next layer");
						ImGui::Text("  blocked them as a solid plate; see 'Cut-outs: No Solid Cards Past the Layer Limit'). Unreadable alpha: hits on a");
						ImGui::Text("  cut-out whose texture could not be read there (solid unless 'Cut-outs Without Readable Alpha: Partly Transparent').");
						ImGui::Text("  Both counted on the hair pass and the point lights (the sun is not counted).");
					}
				}
				ImGui::Unindent();
			}
		}
		// (53q) Steady Light Shadows (master off = 53p for every part).
		ImGui::Checkbox("Steady Light Shadows", &settings.PointSteadyShadows);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Ray-traced point-light shadows no longer pop in and out when you walk or turn:");
			ImGui::Text("  a light the game gives one of its few shadow maps stays ray traced for as long as it has it (at any distance, never left out");
			ImGui::Text("  by the light limit), so its shadow never switches between the traced one and the shadow map;");
			ImGui::Text("  a static light that just made the list of traced lights keeps its place for 2 s (was 0.5 s), and the three parts below.");
			ImGui::Text("Off: 53p (every part below off too).");
		}
		ImGui::BeginDisabled(!settings.PointSteadyShadows);
		ImGui::Indent();
		ImGui::Checkbox("Fade Shadows In and Out", &settings.PointShadowFade);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("A light's traced shadow fades in over about half a second when the light starts being traced, and fades out the same");
			ImGui::Text("  way when it stops (the light is traced a little longer while its shadow fades), instead of appearing or vanishing at once.");
			ImGui::Text("  Shadows within the screen-space shadows' short reach stay as they were during the fade.");
			ImGui::Text("  When nearby lights regroup (a light joins or leaves a shared shadow), its shadow turns slowly to the new place (at most");
			ImGui::Text("  0.4 degrees per frame at 60 fps) instead of jumping, never doubled or lighter on the way. Off: shadows switch at once.");
		}
		// (53s) Fade Without Flashes (indented under Fade Shadows In and Out; off = 53r).
		{
			ImGui::BeginDisabled(!settings.PointShadowFade);
			ImGui::Indent();
			ImGui::Checkbox("Fade Without Flashes", &settings.PointFadeNoFlash);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Keeps every fade, but a shadow that has faded in never comes back lit at once and fades in a second time.");
				ImGui::Text("  The cause: when you walk toward far lights, a shared far shadow splits into smaller ones; the part that split off");
				ImGui::Text("  could fall under the light limit and lose its shadow in one frame, then fade it in again from nothing.");
				ImGui::Text("  Now such a light keeps its old shadow and fades it out gently (or keeps it, if it stays traced); a light left out");
				ImGui::Text("  past Max Distance fades the same way; a new shadow starts from what was on screen; a light that appears");
				ImGui::Text("  (Light Limit Fix's fade-in) casts its shadow together with its light instead of shining through for a moment.");
				ImGui::Text("Off: 53r.");
			}
			ImGui::Unindent();
			ImGui::EndDisabled();
		}
		ImGui::Checkbox("No Hard Distance Cut", &settings.PointNoHardCut);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Lights near Max Distance fade their traced shadow out over a band (90 %% - 115 %% of Max Distance) instead of losing it");
			ImGui::Text("  at one exact distance.");
			ImGui::Text("Off: the hard cut at Max Distance.");
		}
		ImGui::Checkbox("Merge Far Lights", &settings.PointMergeFar);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Far-away static lights close to each other share one traced shadow (within Far Light Merge Strength x their distance,");
			ImGui::Text("  at least 16 and at most 512 units), so crowded halls stay under the light limit and lights stop swapping in and out of it.");
			ImGui::Text("  Far merged shadows are a little softer. Off: lights merge within Light Merge Distance only.");
		}
		{
			ImGui::BeginDisabled(!settings.PointMergeFar);
			ImGui::Indent();
			ImGui::SliderFloat("Far Light Merge Strength", &settings.PointMergeFarStrength, RayTracingPointLights::kFarMergeStrengthMin, RayTracingPointLights::kFarMergeStrengthMax, "%.2f");
			settings.PointMergeFarStrength = std::isfinite(settings.PointMergeFarStrength) ? std::clamp(settings.PointMergeFarStrength, RayTracingPointLights::kFarMergeStrengthMin, RayTracingPointLights::kFarMergeStrengthMax) : RayTracingPointLights::kFarMergeStrengthDefault;
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("How far apart far lights may be and still share one shadow, as a share of their distance from you (0.05: lights 2000 units");
				ImGui::Text("  away merge within about 100 units). Higher: fewer traced lights, so fewer lights at the limit swap in and out (each swap fades),");
				ImGui::Text("  but far shadows get softer and their direction is averaged over more lights. Lower: sharper far shadows, more swaps.");
				ImGui::Text("  In very crowded halls some swapping at the light limit is expected at any setting; it always fades. Default 0.05 (was 0.15).");
			}
			// (53s) Not Through Walls (indented under Merge Far Lights; off = 53r).
			ImGui::Checkbox("Merge Far Lights: Not Through Walls", &settings.PointMergeFarVisible);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Two far lights share one shadow only if they can see each other: one ray between them must not hit a wall.");
				ImGui::Text("  Without it, lamps in the next room could merge with lamps in this one through the wall, and their shared shadow lit");
				ImGui::Text("  a dark room from far away. A pair is tested once (a few frames after it first comes up; up to 64 rays a frame,");
				ImGui::Text("  then nothing while the lights stay put) and does not merge until the answer is back.");
				ImGui::Text("  It does not change how two lamps in the same open space merge: that is what the strength slider sets.");
				ImGui::Text("Off: 53r.");
			}
			ImGui::Unindent();
			ImGui::EndDisabled();
		}
		// (53u) Lights Joining a Group Fade In (indented under Merge Far Lights, but for every shared shadow: also Light Merge Distance's).
		{
			ImGui::BeginDisabled(!settings.PointShadowFade || !settings.PointFadeNoFlash);
			ImGui::Indent();
			ImGui::Checkbox("Lights Joining a Group Fade In", &settings.PointJoinFade);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("A light that starts sharing a shadow that is already shown (it joins a merged group as you walk) fades its shadow in");
				ImGui::Text("  over about half a second from what it showed before, instead of getting the full shadow at once (a new shadow popping");
				ImGui::Text("  in). A light moving from a weaker shadow to a stronger one ramps up the same way. A light that is itself just appearing");
				ImGui::Text("  (Light Limit Fix fading it in) still casts its shadow together with its light. Works with Merge Far Lights on or off");
				ImGui::Text("  (Light Merge Distance groups too). Needs Fade Shadows In and Out and Fade Without Flashes.");
				ImGui::Text("Off: 53t.");
			}
			ImGui::Unindent();
			ImGui::EndDisabled();
		}
		ImGui::Unindent();
		ImGui::EndDisabled();
		ImGui::EndDisabled();
		if (!pointOffReason.empty()) {
			RtErrorLine("Point-light shadows were switched off automatically", pointOffReason);
			// The saved setting stays on (the next session tries again); Retry tries now.
			if (pointAutoOff && ImGui::SmallButton("Retry Point Lights"))
				pointRequested = false;
		}

		if (ImGui::TreeNodeEx("Advanced")) {
			ImGui::BeginDisabled(!settings.PointLights);
			{
				// (47n) The tier's values in effect; an edit switches to Custom, seeded from the tier shown, then the edited value.
				const PointTierParams cur = ResolvePointTier();
				PointTierParams v = cur;
				const char* kNames[6] = { "1", "2", "3", "4", "5", "6" };  // (48a) up to 6
				bool changed = false;
				int index = std::clamp(v.k, 1, 6) - 1;
				if (ImGui::Combo("Lights per Pixel", &index, kNames, 6)) {
					v.k = std::clamp(index, 0, 5) + 1;
					changed = true;
				}
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("How many of the lights that light a pixel most are traced there (one ray each). High: 2.");
					ImGui::Text("  Weaker lights at that pixel keep their old shadows. More = slower. 5 or 6 take extra video memory (about 16 bytes");
					ImGui::Text("  per pixel at the render resolution, freed again after a while at 4 or less).");
				}
				ImGui::BeginDisabled(!settings.PointLightsInteriors);
				int indexInterior = std::clamp(v.kInterior, 1, 6) - 1;
				if (ImGui::Combo("Lights per Pixel Indoors", &indexInterior, kNames, 6)) {
					v.kInterior = std::clamp(indexInterior, 0, 5) + 1;
					changed = true;
				}
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("Indoors many lights overlap: Medium 3, High 4, Ultra 6 catch nearly all of the light (crowded halls such as the Blue Palace");
					ImGui::Text("  gain most from 4 and up). 5 or 6 trace up to 50 %% more rays than 4 and take extra video memory. 2 or 1 = cheaper.");
				}
				ImGui::EndDisabled();
				// (48c) Extra Lights Where Crowded: (53q) a switch again (default on).
				ImGui::Checkbox("Extra Lights Where Crowded", &settings.PointExtraSlots);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("With fewer than 6 lights per pixel: where another light still adds at least 7 %% of a pixel's point light, it is traced");
					ImGui::Text("  there too (up to 6 in all). Slots 5 - 6 take extra video memory (about 16 bytes per pixel at the render resolution).");
					ImGui::Text("Off: exactly Lights per Pixel lights per pixel; no extra rays, the slot 5 - 6 memory is freed after a while.");
				}
				// (53s) Extra Lights: Skip Where Unused (indented under Extra Lights Where Crowded; off = 53r).
				ImGui::BeginDisabled(!settings.PointExtraSlots);
				ImGui::Indent();
				ImGui::Checkbox("Extra Lights: Skip Where Unused", &settings.PointExtraTileSkip);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("The shadow denoiser (Penumbra v2) no longer reads the 5th / 6th light's data where no pixel within 32 pixels uses");
					ImGui::Text("  those slots (most of the screen: extra lights are traced at a few spots). The result is exactly the same; it only");
					ImGui::Text("  saves work (up to about half a millisecond at 1080p). Only with 4 or fewer lights per pixel.");
					ImGui::Text("Off: 53r.");
				}
				ImGui::Unindent();
				ImGui::EndDisabled();
				{
					const auto& rtStats = backend.GetStats();
					const bool traced = PointLightsOn() && settings.Enabled && pointThisFrame;
					const double extraPct = traced && pointExtraThisFrame && rtStats.pointTracedPixelsPerFrame > 0 && rtStats.pointExtraPixelsPerFrame >= 0 ?
					                            100.0 * static_cast<double>(rtStats.pointExtraPixelsPerFrame) / static_cast<double>(rtStats.pointTracedPixelsPerFrame) :
					                            -1.0;
					ImGui::Indent();
					if (extraPct >= 0.0)
						ImGui::TextDisabled("Cost now: extra lights traced at %.1f %% of the lit pixels; point-light trace %.2f ms GPU", extraPct, std::max(rtStats.lastPointGpuMs, 0.0f));
					else
						ImGui::TextDisabled("Cost now: no extra lights this frame; point-light trace %.2f ms GPU", traced ? std::max(rtStats.lastPointGpuMs, 0.0f) : 0.0f);
					ImGui::Unindent();
				}
				changed |= ImGui::SliderInt("Max Lights", &v.maxSources, 8, static_cast<int>(RayTracingPointLights::kMaxSources));
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text("Shadow-casting lights per frame at most (the ones that matter most on screen). Lights within 64 units count as one"
								" (with the Remainder Ray on: within Light Merge Distance, below).");
				changed |= ImGui::SliderFloat("Max Distance", &v.distance, 512.0f, 8192.0f, "%.0f units");
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text("Lights farther from the camera keep their old shadows. 70 units = 1 m. High: 3500 (about 50 m).");
				changed |= ImGui::Checkbox("Plants and Cut-Outs Block Point Lights Outdoors", &v.alphaOutdoors);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("On (High and Ultra): at night leaves, bushes and cut-out shapes (fences, nets) cast shadows from torches and campfires,");
					ImGui::Text("  for the kinds traced with their cut-out (Foliage / Cut-outs under Objects in Ray Tracing). A little slower.");
					ImGui::Text("Off: outdoors only solid shapes block point lights.");
				}
				if (changed) {
					if (settings.PointQuality != kTierCustom) {
						CopyPointTierToCustom(settings.PointQuality);
						settings.PointQuality = kTierCustom;
					}
					if (v.k != cur.k)
						settings.PointLightsPerPixel = ValidPointK(v.k);
					if (v.kInterior != cur.kInterior)
						settings.PointLightsPerPixelInterior = ValidPointK(v.kInterior);
					if (v.maxSources != cur.maxSources)
						settings.PointLightsMaxSources = std::clamp(v.maxSources, 8, static_cast<int>(RayTracingPointLights::kMaxSources));
					if (v.distance != cur.distance)
						settings.PointLightsDistance = std::clamp(v.distance, 512.0f, 8192.0f);
					if (v.alphaOutdoors != cur.alphaOutdoors)
						settings.PointLightsAlphaOutdoors = v.alphaOutdoors;
				}
			}
			// (50o) Light Merge Distance: not a tier value (editing it does not switch to Custom). (50r) The remainder ray is always on: no
			// longer disabled with it, label without "(with Remainder Ray)".
			ImGui::SliderFloat("Light Merge Distance", &settings.PointRemainderMergeDistance, 0.0f, RayTracingPointLights::kRemainderMergeMax,
				"%.0f units", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Lights closer together than this share one shadow (default 16: the flames of one candle plate or one chandelier arm");
				ImGui::Text("  are a few units apart, separate plates or sconces about 40 and more).");
				ImGui::Text("  The grouping depends only on where the lights are now, not on what was seen before, so walking around never changes it;");
				ImGui::Text("  a shared shadow is cast from an area as wide as its lights are spread (soft, never from an empty point between them).");
				ImGui::Text("  0 = every light its own shadow. Larger = fewer shadows to trace (cheaper), but neighbouring fixtures start to share one.");
				ImGui::Text("  The lights without a ray of their own at a pixel still cast a softer, shared shadow through the remainder ray.");
				if (pointRemFailed)
					ImGui::Text("The remainder ray failed this session: lights within 64 units count as one instead.");
			}
			// (53aa) Penumbra v2: Fast Path (off = 53w exactly) and, under it, Fast Plane Test (default off: not bit-exact).
			ImGui::Checkbox("Penumbra v2: Fast Path", &settings.PointV2FastPath);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("The Penumbra v2 shadow denoiser runs a faster version of its passes: fewer texture reads per neighbour, shared reads");
				ImGui::Text("  between lights, its stabilise pass from on-chip memory, no copies before its fill pass. The picture is exactly the");
				ImGui::Text("  same, bit for bit (checked by replaying recorded frames through both). Saves about 0.2 - 0.4 ms GPU at 1080p.");
				ImGui::Text("  Takes about 8 bytes per pixel at the render resolution (about 30 MB at 2560 x 1440).");
				ImGui::Text("  Only with Denoiser = Penumbra v2; Penumbra, Off and DLSS RR run as before.");
				if (pointV2FastFailed)
					ImGui::Text("Its shaders or textures failed this session: the old passes run.");
				ImGui::Text("Off: 53w.");
			}
			ImGui::BeginDisabled(!settings.PointV2FastPath);
			ImGui::Indent();
			ImGui::Checkbox("Penumbra v2: Fast Plane Test", &settings.PointV2FastPlane);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Test, not exact: the denoiser decides whether a neighbour lies on the same surface with a cheaper formula (from the");
				ImGui::Text("  screen depth directly, no 3D position per neighbour). In recorded frames about 0.01 %% of the shadow values change,");
				ImGui::Text("  by up to about a quarter at single pixels on surface edges; the measured saving was within the noise.");
				ImGui::Text("Off (default): the exact test.");
			}
			// (53ah) The soft-light cost switches (all off: 53ae exactly). Each measured offline on recorded frames (tools\plreplay plsoft).
			ImGui::Checkbox("Penumbra v2: Count Filter Work", &settings.PointV2CountWork);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Counts per frame how often the shadow denoiser ran its expensive steps (the search for nearby shadow, the wide filter,");
				ImGui::Text("  the short-history rebuild) and how often the switches below skipped them. Shown under Diagnostics and written to F7");
				ImGui::Text("  (rt_pl_dn_probe ... rt_pl_dn_fix_slots). Changes nothing in the picture; about 0.01 - 0.02 ms GPU.");
				if (pointV2StatsFailed)
					ImGui::Text("Its shader or counter failed this session: off.");
			}
			ImGui::Checkbox("Penumbra v2: Tile Classification", &settings.PointV2TileClass);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("A small pass first notes, per 8 x 8 pixel block and per light, whether any ray nearby was blocked and how close the");
				ImGui::Text("  nearest blocker was (as NVIDIA's SIGMA and AMD's shadow denoiser do). Then: where every ray of a light within 32 pixels");
				ImGui::Text("  is lit, or every one is blocked, the wide filter is skipped (the result there is exactly the same), and the 12-ray");
				ImGui::Text("  search for nearby shadow is replaced by that note (it takes the closest blocker: edges stay as sharp or sharper).");
				ImGui::Text("  About 7 MB at 2560 x 1440.");
				if (pointTileClassFailed)
					ImGui::Text("Its shaders or buffers failed this session: off.");
			}
			ImGui::Checkbox("Penumbra v2: History-Scaled Wide Pass", &settings.PointV2HistScale);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Once a light's shadow at a pixel has 8 or more frames of history, the wide filter does less (as NVIDIA's REBLUR does):");
				ImGui::Text("  none where the history already agrees with this frame's 3 x 3 neighbours, otherwise 6 instead of 12 taps on a disc");
				ImGui::Text("  that shrinks as the history grows. Mostly saves time with soft lights (window fills, large lamps) standing still.");
				ImGui::Text("Off by default: on recorded frames it saved only 0.03 - 0.1 ms at 1080p but made a soft light's shadow measurably");
				ImGui::Text("  noisier (5 - 14 %% further from the true value). For A/B only.");
			}
			ImGui::Checkbox("Penumbra v2: Entry Without Double Work", &settings.PointV2Entry);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("When a light's shadow appears at a pixel (a new light, a disocclusion), the short-history rebuild already filters it");
				ImGui::Text("  widely; the wide filter no longer does the same work again on those pixels. The filters also turn their tap pattern");
				ImGui::Text("  once per 8 x 8 block instead of per pixel (neighbouring pixels read neighbouring texels: faster).");
			}
			// (53ak) The fixed cost of the passes after the main one.
			ImGui::Checkbox("Penumbra v2: Skip Temporal Sweep Without History", &settings.PointV2StabSkip);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("The temporal pass compares each pixel's history with its 5 x 5 neighbours. Where no light at the pixel has a history");
				ImGui::Text("  (right after a camera cut, a new light) that comparison is not used, so it is skipped. The same picture, about 0.2 ms");
				ImGui::Text("  less at 1080p on those frames.");
			}
			ImGui::Checkbox("Penumbra v2: 3x3 Temporal Neighbourhood", &settings.PointV2Stab3x3);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("The temporal pass compares the history with the 3 x 3 neighbours instead of 5 x 5 (an option NVIDIA's SIGMA has).");
				ImGui::Text("  About 0.27 ms less at 1080p every frame, but on recorded frames soft shadows flickered about 4 %% more and a newly");
				ImGui::Text("  appearing light's shadow was slightly less accurate. Off by default; for A/B only.");
			}
			ImGui::Checkbox("Penumbra v2: History Fix Performance Mode", &settings.PointV2FixPerf);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("The rebuild of pixels with a short history (moving things, new lights, camera cuts) uses the smaller settings of");
				ImGui::Text("  NVIDIA's REBLUR performance mode: its sparkle check looks 3 pixels around instead of 4, and its 5 x 5 grid skips");
				ImGui::Text("  the four corners. About 0.1 ms less at 1080p while moving, about 0.65 ms less on a camera cut or a new light;");
				ImGui::Text("  on recorded frames no measurable loss.");
			}
			ImGui::Checkbox("Penumbra v2: Shared-Memory Remainder", &settings.PointV2RemShared);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("The temporal pass of the remainder ray (the lights that do not get a ray of their own) reads its 5 x 5 neighbours");
				ImGui::Text("  once per 8 x 8 block into shared memory. The same picture, about 0.07 ms less at 1080p where many lights overlap.");
			}
			// (53an) The temporal pass's history clamp on moving characters.
			ImGui::Checkbox("Penumbra v2: Anti-Lag", &settings.PointV2AntiLag);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("The shadow of a moving character (or a character walking through a shadow) trailed about one frame behind. The temporal");
				ImGui::Text("  pass now trusts the old frame less where it disagrees with this frame (the same rule the remainder ray already uses).");
				ImGui::Text("  On recorded frames: about a third less trailing for a moving caster, about 70 %% less for a character walking through");
				ImGui::Text("  a shadow, soft shadows about 3 - 6 %% more flicker. Off: the previous behaviour exactly.");
			}
			// (53ax) PointDenoiseV2CS / PointDenoiseV2FastCS kPLFlagFollowOpening.
			ImGui::Checkbox("Penumbra v2: Follow Opening Softness", &settings.PointV2FollowOpening);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("With 'Window Beams: Softness From the Opening' a window beam's shadow edge can be many times wider than before (the light");
				ImGui::Text("  comes from the whole opening). The shadow denoiser now blurs such an edge as wide as it really is (up to 32 pixels) with");
				ImGui::Text("  more samples, instead of at most 12 pixels: the grain under soft window light settles. Contact shadows stay sharp (the");
				ImGui::Text("  blur is never wider than the edge itself). Only window beams; other lights as before. Off: 53aw.");
			}
			// (53at) The wide filter on half-resolution block means.
			ImGui::Checkbox("Penumbra v2: Half-Resolution Wide Filter", &settings.PointV2HalfWide);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("The wide blur of soft shadow edges (4 px and wider) reads averages of 2 x 2 pixel blocks (same light, same surface)");
				ImGui::Text("  instead of single pixels, with half the reads. On recorded frames: soft shadows calmer and closer to the true shape");
				ImGui::Text("  (7 - 25 %% less error, up to 22 %% less flicker), about 0.1 - 0.24 ms less at 1080p; the edge of a moving character's");
				ImGui::Text("  shadow 1 - 3 %% less accurate. Off by default; for A/B.");
			}
			// (53au) The Stab / Fix sweeps' per-slot sums in registers.
			ImGui::Checkbox("Penumbra v2: Register Sweeps", &settings.PointV2RegSweep);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("The temporal pass and the short-history rebuild keep their running sums in fast registers instead of slower");
				ImGui::Text("  scratch memory. The same picture bit for bit; about 0.15 ms less at 1080p while moving and about 0.3 ms less on");
				ImGui::Text("  a camera cut or a new light.");
			}
			if (pointV2RegSweepFailed)
				ImGui::TextDisabled("Penumbra v2: Register Sweeps: its shader variants did not compile this session (off).");
			// (53aw) Light Rebuild's smaller anti-firefly ring alone (measured no loss: default on); Light Rebuild includes it.
			ImGui::BeginDisabled(settings.PointV2LiteFix);
			ImGui::Checkbox("Penumbra v2: Smaller Sparkle Check", &settings.PointV2RingFix);
			ImGui::EndDisabled();
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("When a shadow is rebuilt because it has little or no history (a camera cut, a new light, moving things), its check");
				ImGui::Text("  for single bright sparkles looks 2 pixels around instead of 3. On recorded frames no measurable difference in the");
				ImGui::Text("  picture; about 0.3 ms less at 1080p (about 0.55 ms at 1440p) on a camera cut or a new light. Included in Light");
				ImGui::Text("  Rebuild (greyed out while that is on).");
			}
			if (pointV2RingFixFailed)
				ImGui::TextDisabled("Penumbra v2: Smaller Sparkle Check: its shader variant did not compile this session (off).");
			// (53av) The short-history rebuild with fewer reads (camera cuts, new lights).
			ImGui::Checkbox("Penumbra v2: Light Rebuild", &settings.PointV2LiteFix);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Pixels whose shadow has no or little history (a camera cut, a new light, moving things) are rebuilt with fewer reads:");
				ImGui::Text("  the sparkle check looks 2 pixels around instead of 3, and a brand-new shadow is rebuilt from 8 neighbours instead");
				ImGui::Text("  of 20. On a camera cut about 0.7 ms less at 1080p (about 1.3 ms at 1440p), on a new light about 0.26 ms less.");
				ImGui::Text("  On recorded frames the shadow right after a cut is about 0.5 - 1.4 %% less accurate and flickers about 2 %% more");
				ImGui::Text("  for a few frames. Off by default; for A/B.");
			}
			if (pointV2LiteFixFailed)
				ImGui::TextDisabled("Penumbra v2: Light Rebuild: its shader variant did not compile this session (off).");
			ImGui::Unindent();
			ImGui::EndDisabled();
			// (50b) Retired (fixed at the saved values): Fixture Clearance 20, Carrier Clearance 28, Non-RT Casters: RT Caster Contact Length 8,
			// Close-Contact Shadows on Characters on, Smooth Hard Edges on, Steady Edges on, Dark Side Test Tolerant, Grazing-Angle Offset on,
			// Soft Hand-Off for Weak Lights on; Smooth Shadow Edges (extra rays) deleted.
			// (48o) Fixed on, no switches any more: (47r) Reuse the Sun's Surface Probe Everywhere; (47x) Smoother Shadow Edges, Trace Lights on
			// Curved Surfaces Reliably, Close-Contact Shadows on Characters; (48m) Moving Characters: Clean Shadow History; (48k) Point Lights:
			// Noise Fix with Decorrelated Sampling, Stable Penumbra, Close Blockers: Minimum Blur ((49m) Consistent Dark Side: Dark Side Test above); (47z) Window Beams:
			// Respect Their Range, Stable Light Choice When the Camera Moves, (48c) its Jitter Fix. Fixed off: (46c) Skip the Game's Shadow
			// Maps for RT-Shadowed Lights and its (47w) Adaptive child.
			if (pointCleanFailed)
				ImGui::TextDisabled("Moving Characters: Clean Shadow History: its shader variant did not compile this session (off).");
			if (pointNoiseFixFailed)
				ImGui::TextDisabled("Point Lights: Noise Fix: its denoiser variant did not compile this session (only its ray parts act).");
			ImGui::EndDisabled();
			ImGui::TreePop();
		}

		if (ImGui::TreeNodeEx("Diagnostics")) {
			// (50h) Capture Shadow Pipeline Frames: first, not disabled with the point lights off (it then records why nothing ran).
			DrawPointCapture();
			// (53ax) A/B for the deterministic transmittance of the coverage candidates (Visibility.hlsli g_visTransmit).
			ImGui::Checkbox("Clothing and Hair Shadows: Stochastic (Old)", &settings.VisCoverageStochastic);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("For comparison only. On: point-light rays through see-through clothing (Own Clothing Cut-outs: Average Coverage) and");
				ImGui::Text("  through hair (Hair Shadow Density, Own Hair: Partial Transmission) are again let through or stopped at random by");
				ImGui::Text("  coverage, as in 53al - 53aw (the 0 / 1 noise under a sheer bodysuit with Penumbra v2). Off (53ax): each ray keeps");
				ImGui::Text("  exactly the share of its light the layers let through. Also applies to Hair: Own Shadow Rays. The sun is unchanged.");
			}
			// (53b) Window Light Beams (fixed on) and Lights Without a Visible Flame (fixed at Soft) retired: switches removed, keys ignored.
			ImGui::Separator();
			if (PointLightsOn() && InteriorsOn() && settings.Enabled && Util::IsInterior()) {
				const auto& sc = scene.GetStats();
				const auto& st = backend.GetStats();
				const auto& ps = pointSelector.GetStats();
				ImGui::Text("Interior: %s, %u shapes, %.2f M triangles, %u BLAS (%s), capture %.1f ms CPU in total", sc.interior ? (scene.HasCoverage() ? "captured" : "capturing") : "not captured",
					sc.interiorShapes, static_cast<double>(sc.interiorTriangles) / 1e6, st.blasCount, Megabytes(st.blasBytes + st.scratchBytes + st.tlasBytes).c_str(),
					sc.interiorGatherMs);
				ImGui::Text("  Ready %s after entering; window masks %u; window beams %u, spot lights %u traced; mask channels written %u",
					interiorReadyMs >= 0.0f ? std::format("{:.0f} ms", interiorReadyMs).c_str() : "-", sc.windowMasks, pointThisFrame ? ps.beams : 0u,
					pointThisFrame ? ps.spots : 0u, maskChannelsWritten);
				ImGui::Text("  Engine shadow maps left out: %u this frame (%llu so far, %llu frames with the fallback only)%s", skippedLastFrame,
					static_cast<unsigned long long>(skippedTotal), static_cast<unsigned long long>(skipFallbackFrames),
					ps.spotsInvalid ? std::format("; {} spot lights left to the game (cone unreadable)", ps.spotsInvalid).c_str() : "");
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("Window masks: Window Shadows Ultimate's window shapes traced with their cut-out (needs the alpha-tested trace).");
					ImGui::Text("Mask channels: the game's shadow lights whose shadow (the shadow mask) ray tracing writes this frame.");
					ImGui::Text("Fallback: a light whose shadow map was left out but whose ray-traced result was missing gets no shadow that frame (should stay 0).");
					ImGui::Text("Box: %.0f x %.0f x %.0f units", sc.interiorBounds[3] - sc.interiorBounds[0], sc.interiorBounds[4] - sc.interiorBounds[1],
						sc.interiorBounds[5] - sc.interiorBounds[2]);
				}
				// (53am)
				if (settings.PointBeamOpening) {
					const auto& bo = beamOpeningStats;
					ImGui::Text("  Softness From the Opening: %u beams: %u soft from their opening, %u kept crisp (window masks), %u kept crisp (patterned), "
								"%u no opening found, %u still measuring; %u aimed fills follow",
						bo.beams, bo.soft, bo.masked, bo.patterned, bo.none, bo.pending, bo.aimed);
					for (const auto& e : beamOpenings.Entries()) {
						if (!e.done || !e.fit.Soft())
							continue;
						// The beam's cone as the trace takes it where the beam's axis through the opening meets the floor of the box (half angle).
						double tanFloor = 0.0;
						if (e.beam.dir[2] < -0.05) {
							const double t = (static_cast<double>(sc.interiorBounds[2]) - e.centre[2]) / e.beam.dir[2];
							const double p[3] = { e.centre[0] + e.beam.dir[0] * t, e.centre[1] + e.beam.dir[1] * t, e.centre[2] + e.beam.dir[2] * t };
							tanFloor = RayTracingBeamOpening::PixelTan(e.centre, e.beam.dir, e.fit.rEq, p, 0.0);
						}
						ImGui::Text("    opening %.0f units across (equivalent disc), %.0f from the light; the beam's softness on the floor below it: %.1f deg (half angle)",
							2.0 * e.fit.rEq, e.fit.h, std::atan(tanFloor) * 57.29578);
					}
				}
			}
			if (PointLightsOn() && settings.Enabled) {
				const auto& ps = pointSelector.GetStats();
				const auto& rt = backend.GetStats();
				ImGui::Text("This frame: %u lights traced (K %u) of %u candidates (%u merged, %u over the cap, %u engine shadow lights); %u lights in use",
					pointThisFrame ? ps.sources : 0u, pointThisFrame ? pointK : 0u, ps.candidates, ps.merged, ps.capped, ps.native, ps.used);
				ImGui::Text("  of which the player's own lights %u, spell / effect lights %u, carried by other characters %u; plants / cut-outs tested %s",
					pointThisFrame ? ps.player : 0u, pointThisFrame ? ps.effects : 0u, pointThisFrame ? ps.carried : 0u, backend.PointAlphaLastFrame() ? "yes" : "no");
				if (settings.PointSteadyShadows)  // (53q)
					ImGui::Text("  Steady Light Shadows: %u fading out, %u waiting for a slot, %u merged by Merge Far Lights; %u moving to another group (%u carriers, %u on the old group)",
						pointThisFrame ? ps.fading : 0u, pointThisFrame ? ps.fadeWaiting : 0u, ps.farMerged, pointThisFrame ? ps.retagHeld : 0u,
						pointThisFrame ? ps.carriers : 0u, pointThisFrame ? ps.retagDelayed : 0u);
				if (settings.PointSteadyShadows && settings.PointShadowFade && settings.PointFadeNoFlash)  // (53s)
					ImGui::Text("  Fade Without Flashes: %u lights keep a shadow that fades out (their group under the light limit, or left out)", pointThisFrame ? ps.fadeOutHeld : 0u);
				if (settings.PointSteadyShadows && settings.PointShadowFade && settings.PointFadeNoFlash && settings.PointJoinFade)  // (53u)
					ImGui::Text("  Lights Joining a Group Fade In: %u lights fading their shadow in toward their new group's", pointThisFrame ? ps.joinFading : 0u);
				if (settings.PointSteadyShadows && settings.PointMergeFar && settings.PointMergeFarVisible)  // (53s)
					ImGui::Text("  Not Through Walls: %u far merges refused (a wall between), %u waiting for their wall test; %u test rays this frame, %u pairs known",
						ps.farRefusedWall, ps.farRefusedUnknown, ps.pairRays, ps.pairCached);
				if ((settings.PointBodyBeam || settings.PointBodyLamp) && settings.PointBodySmooth) {  // (53v)
					const auto& sk = backend.GetSkinStats();
					const auto& ns = backend.GetNormalsStats();  // (S1.2 review) the normals unit's counters
					ImGui::Text("  Smooth-Surface Ray Start: %u characters with vertex normals (%u without), %.2f M triangles; normals %.1f MB, triangle records %.1f MB",
						ns.surfaceGroupsLastFrame, ns.surfaceGroupsMissingLastFrame, static_cast<double>(ns.surfaceTrianglesLastFrame) / 1e6,
						static_cast<double>(sk.normalBytes) / (1024.0 * 1024.0), static_cast<double>(ns.surfaceBytes) / (1024.0 * 1024.0));
				}
				ImGui::Text("Cost: trace %.2f ms GPU, %s rays per frame; denoiser %.2f ms GPU; selection %.3f ms CPU",
					std::max(rt.lastPointGpuMs, 0.0f), rt.pointRaysPerFrame >= 0 ? std::format("{:.2f} M", static_cast<double>(rt.pointRaysPerFrame) / 1e6).c_str() : "?",
					PointDenoiserGpuMs(false), pointCpuMs);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("GPU times are the last samples (the denoiser's only while the Performance Overlay or an F7 trace runs).");
					std::string reasons;
					for (int i = 0; i < 8; ++i)
						if (ps.byReason[i])
							reasons += std::format("{}{} {}", reasons.empty() ? "" : ", ", RayTracingPointLights::kRejectNames[i], ps.byReason[i]);
					ImGui::Text("Left out this frame: %s", reasons.empty() ? "none" : reasons.c_str());
					ImGui::Text("Not classified yet (asked again next frame): %u; classifier cache %u lights, %llu read so far; new slots this frame %u",
						ps.pending, Util::LightCensus::ClassifierCacheSize(), static_cast<unsigned long long>(Util::LightCensus::ClassifierReads()), ps.slotChanges);
				}
				// (53ah) Penumbra v2: Count Filter Work (the newest read-back, a few frames old).
				if (settings.PointV2CountWork && pointV2CountUsed && pointV2StatsFrame != 0) {
					const auto& v = pointV2StatsValues;
					auto m = [](std::uint32_t a_n) { return static_cast<double>(a_n) / 1e6; };
					ImGui::Text("Penumbra v2 work (M per frame): search %.2f, wide filter %.2f (%.1f M taps), skipped by tiles %.2f / history %.2f / entry %.2f; "
								"rebuilt %.2f M pixels (%.2f M lights)",
						m(v[0]), m(v[1]), m(v[2]), m(v[3]), m(v[4]), m(v[5]), m(v[6]), m(v[7]));
					if (auto _tt = Util::HoverTooltipWrapper()) {
						ImGui::Text("Pixel-and-light pairs per frame: search = the 12-ray search for nearby shadow, wide filter = the wide pass (taps: texture");
						ImGui::Text("  reads it made); skipped = wide passes left out by Tile Classification / History-Scaled Wide Pass / Entry Without Double");
						ImGui::Text("  Work; rebuilt = the short-history rebuild (Short-History Fill). Same numbers as F7 rt_pl_dn_probe ... rt_pl_dn_fix_slots.");
					}
				}
				// (46s)
				ImGui::Text("Steady positions: %u at the rest point, %u averaged; merge kept %u; meshless lights: %u snapped, %u own, %u skipped",
					ps.steadyParent, ps.steadyAverage, ps.mergeKept, ps.snapped, ps.meshlessOwn, ps.meshlessSkipped);
				// (50o)
				if (ps.fixedMerge)
					ImGui::Text("Merging (Remainder Ray): within %.0f units, no history; %u lights merged, %u sources traced as an area light (largest %.0f units)",
						ps.fixedMergeDistance, ps.merged, ps.areaGroups, ps.areaEmitterMax);
				// (50a)
				ImGui::Text("Lights without a visible flame (data test): %u; not picked by the old name rule %u, picked only by it %u; "
							"Soft: %u with a fire / lamp in range, %u without, largest emitter %.0f units",
					ps.fillLights, ps.fillNewVsName, ps.fillNameOnly, ps.fillSoftNear, ps.fillSoftFar, ps.fillEmitterMax);
				// (53aj)
				if (settings.HairOwnRays) {
					const auto& hs = backend.GetStats();
					ImGui::Text("Hair: Own Shadow Rays: %s; %s hair pixels, %s rays per frame (layer %.1f MB)", backend.HairRecordedLastFrame() ? "traced" : "not traced",
						hs.hairPixelsPerFrame >= 0 ? std::format("{}", hs.hairPixelsPerFrame).c_str() : "?", hs.hairRaysPerFrame >= 0 ? std::format("{}", hs.hairRaysPerFrame).c_str() : "?",
						static_cast<double>(backend.HairLayerBytes()) / (1024.0 * 1024.0));
				}
				// (53p)
				if (settings.PointGiveToFires)
					ImGui::Text("  Given to nearby fires: %u (%u to two fires, %u still fading their own disc; %u waiting for a fire's shadow to fade in or out)",
						ps.giveLights, ps.giveTwo, ps.giveFading, ps.giveHeld);  // (53u)
				if (settings.PointWindowFill && Util::IsInterior()) {
					const auto& bs = backend.GetStats();
					ImGui::Text("Window fill lights traced soft: %u candidates, %u sources (largest emitter %.0f units), %u fixtures lost their source to them;",
						ps.windowFillCandidates, pointThisFrame ? ps.windowFillSources : 0u, ps.windowEmitterMax, ps.windowFillDisplaced);
					ImGui::Text("  per pixel: %s with a window fill traced, %s of them pushed a candle / fire out of the pixel's traced lights",
						bs.pointWindowPixelsPerFrame >= 0 ? std::format("{}", bs.pointWindowPixelsPerFrame).c_str() : "?",
						bs.pointWindowDisplacePerFrame >= 0 ? std::format("{}", bs.pointWindowDisplacePerFrame).c_str() : "?");
				}
				// (46x)
				ImGui::Text("Fill lights: %u direct traced (%u aimed at a window spot, %u soft point), %u taken as fixtures, %u left untraced; "
							"negative lights %u; beams by the wider rule %u",
					ps.fillDirectAimed + ps.fillDirectPoint, ps.fillDirectAimed, ps.fillDirectPoint, ps.fillFixture, ps.fillAmbient, ps.negative, ps.beamsWider);
				if (Util::IsInterior()) {
					if (!ps.cameraInRoom)
						ImGui::Text("Portals: no room bounds around the camera (nothing changed this frame)");
					else
						ImGui::Text("Portals: %u room-bound lights, %u behind portals (%u not traced), %u limited to their rooms' box; %u rooms unreadable (left as 46w)",
							ps.portalStrict, ps.portalAway, ps.portalDropped, ps.portalBoxed, ps.portalBadRooms);
				}
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("Counted among the lights that passed the distance / radius / brightness rules. An F6 census lists each light's class");
					ImGui::Text("  (rtClass / rtWhy in the file).");
				}
				const auto& reach = pointSelector.Reaching();
				if (!pointThisFrame || reach.empty()) {
					ImGui::Text("Lights reaching the player: none traced");
				} else {
					ImGui::Text("Lights reaching the player (%u):", static_cast<unsigned>(reach.size()));
					for (const auto& e : reach) {
						static constexpr const char* kKinds[3] = { "world", "player's", "spell / effect" };
						ImGui::Text("  #%u %s %s \"%s\": %.0f of %.0f units away%s%s%s", e.slot, kKinds[std::min<std::uint32_t>(e.kind, 2u)],
							Util::LightCensus::CategoryName(static_cast<Util::LightCensus::Category>(e.category)), e.label[0] ? e.label : "?", e.distance, e.radius,
							e.members > 1 ? std::format(", {} lights{}", e.members, e.snapped ? std::format(" ({} snapped)", e.snapped) : std::string()).c_str() : "",
							e.native ? ", game shadow light" : "", e.steady ? ", steady" : "");
					}
				}
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("Ray-traced shadow sources whose light range covers you this frame (#slot, kind, census category, name of its brightest light).");
					ImGui::Text("A shadow on you comes from one of these, or from a light that is not ray traced. An F6 census records the same list.");
				}
			} else {
				ImGui::TextDisabled("Not tracing point lights right now.");
			}
			ImGui::TreePop();
		}
		ImGui::TreePop();
	}
	ImGui::PopID();
}

void RayTracing::DrawAOPage()
{
	ImGui::PushID("rtAOPage");
	DrawMasterHeader();
	if (ImGui::TreeNodeEx("Ambient Occlusion", ImGuiTreeNodeFlags_DefaultOpen)) {
		// (47n) Off / Low / Medium / High / Ultra / Custom (Off = AO false; AOQuality kept).
		{
			int pick = settings.AO ? std::clamp(settings.AOQuality, 0, kTierCustom) + 1 : 0;
			if (ImGui::Combo("Quality##AO", &pick, kTierNames, IM_ARRAYSIZE(kTierNames))) {
				pick = std::clamp(pick, 0, kTierCustom + 1);
				settings.AO = pick != 0;
				if (pick != 0)
					settings.AOQuality = pick - 1;
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Ray-traced ambient occlusion (outdoors inside the traced area, and indoors with Indoors Too): the soft darkening in");
				ImGui::Text("  corners, under ledges and around objects comes from short rays against the ray-traced scene, so it no longer");
				ImGui::Text("  disappears when whatever casts it leaves the screen. Outdoors, farther away it fades back to Screen Space GI's AO.");
				ImGui::Text("Terrain and grass are not in the ray-traced scene: their darkening still comes from Screen Space GI.");
				if (!settings.AO)
					ImGui::Text("Off: ambient occlusion exactly as before (Screen Space GI). Needs Ray Tracing and Screen Space GI on.");
				else if (settings.AOQuality < kTierCustom)
					ImGui::Text("%s", kAOTiers[settings.AOQuality].tooltip);
				else
					ImGui::Text("Custom: the values under Advanced.");
				ImGui::Text("Changing a value under Advanced switches to Custom (starting from the tier shown); picking a tier keeps your Custom values.");
			}
		}
		ImGui::BeginDisabled(!settings.AO);
		ImGui::SliderFloat("Strength", &settings.AOStrength, 0.0f, 2.0f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("1 = as traced. Lower = lighter, higher = darker.");
			ImGui::Text("The broad darkening only (under roofs, along walls, around large objects); the small creases have their own");
			ImGui::Text("  Detail Strength.");
		}
		ImGui::SliderFloat("Detail Strength", &settings.AODetailStrength, 0.0f, 2.0f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("The fine darkening right next to surfaces: stone joints, where a door frame meets the wall, between ivy layers,");
			ImGui::Text("  under small objects. 1 (default) = as traced; higher = deeper creases without darkening whole areas.");
		}
		ImGui::SliderFloat("Ray Length", &settings.AORayLength, kAORayLengthMin, kAORayLengthMax, "%.0f units");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("How far an object may be and still darken a surface. 70 units = 1 m. Default 100 (about 1.4 m). Longer = wider, darker AO.");
		ImGui::Checkbox("Indoors Too##AO", &settings.AOInteriors);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On (default): inside houses, inns, castles and dungeons the room itself (walls, furniture, clutter, people) is captured");
			ImGui::Text("  when you come in (behind the loading screen), and the AO there is ray traced too, everywhere in the interior.");
			ImGui::Text("Off: indoors the AO is Screen Space GI's, exactly as before.");
		}
		if (!interiorOffReason.empty()) {
			RtErrorLine("Indoors was switched off automatically", interiorOffReason);
			if (interiorAutoOff && ImGui::SmallButton("Retry Indoors##AO"))
				aoInteriorRequested = false;
		}
		ImGui::EndDisabled();
		if (!aoOffReason.empty()) {
			RtErrorLine("RT ambient occlusion was switched off automatically", aoOffReason);
			if (aoAutoOff && ImGui::SmallButton("Retry RT Ambient Occlusion"))
				aoRequested = false;
		}
		if (AOOn() && settings.Enabled) {
			const auto& ssgi = globals::features::screenSpaceGI;
			if (!ssgi.loaded || !ssgi.settings.Enabled)
				ImGui::TextColored({ 1.0f, 0.85f, 0.3f, 1.0f }, "Screen Space GI is off: RTAO needs it (it replaces / joins its AO).");
		}

		// (48o) Fixed on, no switches any more: (47n) RTAO: Tight History Near Moving Things and SSGI Contact AO: Uncovered-Area Test,
		// 4-Frame History; (47r) RTAO: Filter Only Where Traced.
		// (50b) Mode (outdoors) and Mode Indoors merged into one choice (it writes both keys). A saved pair that differs shows "Mixed".
		ImGui::BeginDisabled(!settings.AO);
		{
			const char* modes[] = { "RTAO (keeps SSGI contact AO)", "Darker of RTAO and SSGI AO" };
			settings.AOMode = std::clamp(settings.AOMode, 0, static_cast<int>(AOModeKind::Count) - 1);
			settings.AOModeInterior = std::clamp(settings.AOModeInterior, 0, static_cast<int>(AOModeKind::Count) - 1);
			const bool mixed = settings.AOMode != settings.AOModeInterior;
			const std::string preview = mixed ? std::format("Mixed (outdoors: {}, indoors: {})", modes[settings.AOMode], modes[settings.AOModeInterior]) :
			                                    std::string(modes[settings.AOMode]);
			if (ImGui::BeginCombo("Combine with SSGI AO", preview.c_str())) {
				for (int i = 0; i < IM_ARRAYSIZE(modes); ++i) {
					if (ImGui::Selectable(modes[i], !mixed && settings.AOMode == i)) {
						settings.AOMode = i;
						settings.AOModeInterior = i;
					}
				}
				ImGui::EndCombo();
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("How the ray-traced AO joins Screen Space GI's AO, outdoors and indoors alike.");
				ImGui::Text("RTAO (default): ray-traced AO replaces Screen Space GI's AO; SSGI's small contact AO (cm-scale creases) is kept and both");
				ImGui::Text("  darken together (each crease counted once).");
				ImGui::Text("Darker of RTAO and SSGI AO: per pixel the darker of the two (fullest darkening; SSGI's AO is never lost; may bring");
				ImGui::Text("  back some fine crease darkening).");
				ImGui::Text("(50b: was Mode and Mode Indoors.)");
			}
		}
		ImGui::EndDisabled();

		if (ImGui::TreeNodeEx("Advanced")) {
			ImGui::BeginDisabled(!settings.AO);
			{
				// (47n) The tier's values in effect; an edit switches to Custom, seeded from the tier shown, then the edited value.
				const AOTierParams cur = ResolveAOTier();
				AOTierParams v = cur;
				bool changed = false;
				changed |= ImGui::SliderInt("Detail Rays", &v.detailRays, 1, kAODetailRaysMax);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("Short rays per pixel for the fine detail (the long ray's first part is one of them). Low - High 1, Ultra 3.");
					ImGui::Text("  More = smoother creases, costs more GPU time (about +20 %% of the RTAO rays' time per ray).");
				}
				changed |= ImGui::SliderFloat("Max Distance", &v.distance, 1000.0f, 8192.0f, "%.0f units");
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("Outdoors: RTAO fades back to Screen Space GI's AO over the last quarter of this distance (70 units = 1 m).");
					ImGui::Text("  Shorter = cheaper. Indoors there is no fade: the whole interior is traced.");
				}
				changed |= ImGui::Combo("Broad Ray Rate", &v.broadRate, kBroadRateNames, 3);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("Where the broad (long) ray is traced each frame; the fine detail stays on every pixel.");
					ImGui::Text("  Every pixel (Ultra). Half (Medium, High): a checkerboard that swaps every frame. One in four (Low): one pixel of each");
					ImGui::Text("  2 x 2 block, a different one each frame. The blur fills the rest from neighbours on the same surface and the history");
					ImGui::Text("  averages the frames: cheaper, the broad AO a little noisier on thin objects and a little slower to follow motion.");
				}
				changed |= ImGui::Checkbox("Full-Resolution Filter", &v.fullResFilter);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("Off (Low to High): the broad AO is blurred at quarter resolution (wide, smooth, cheap).");
					ImGui::Text("On (Ultra): blurred at full render resolution with a smaller reach (sharper edges, a little grainier, more GPU time).");
				}
				changed |= ImGui::Checkbox("Temporal v2", &v.temporalV2);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("On (Medium and above): a smarter history. Each pixel remembers how many frames it has been seen and");
					ImGui::Text("  averages more of them the longer it stays (up to 10), so still scenes get much calmer. A spot that was just");
					ImGui::Text("  uncovered is recognised by its depth and direction and starts fresh from a wider blur of this frame. Resets at");
					ImGui::Text("  camera cuts. Off (Low): the 47k history.");
				}
				changed |= ImGui::Checkbox("Smooth Normals", &v.smoothNormals);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("On (Medium and above): the AO rays leave each pixel around the smooth surface direction (last frame's G-buffer");
					ImGui::Text("  normal, moved to this frame) instead of the flat facet seen in the depth: low-poly round things (bottles, legs) no");
					ImGui::Text("  longer get one AO value per facet. Off (Low): the facet direction (cheaper).");
				}
				if (changed) {
					if (settings.AOQuality != kTierCustom) {
						CopyAOTierToCustom(settings.AOQuality);
						settings.AOQuality = kTierCustom;
					}
					if (v.detailRays != cur.detailRays)
						settings.AODetailRays = std::clamp(v.detailRays, 1, kAODetailRaysMax);
					if (v.distance != cur.distance)
						settings.AODistance = std::clamp(v.distance, 1000.0f, 8192.0f);
					if (v.broadRate != cur.broadRate)
						settings.AOBroadRate = std::clamp(v.broadRate, 0, 2);
					if (v.fullResFilter != cur.fullResFilter)
						settings.AOFullResFilter = v.fullResFilter;
					if (v.temporalV2 != cur.temporalV2)
						settings.AOTemporalV2 = v.temporalV2;
					if (v.smoothNormals != cur.smoothNormals)
						settings.AOSmoothNormals = v.smoothNormals;
				}
				if (!aoV2Fault.empty())
					RtErrorLine("Temporal v2 was switched off automatically", aoV2Fault);
				if (!aoSmoothFault.empty())
					RtErrorLine("Smooth Normals was switched off for this session", aoSmoothFault);
			}
			// (50m) Broad Term: Temporal Checkerboard Reconstruction (RTAOResolveCS) and (50q) Broad Term: Noise on the Traced Pixels' Own
			// Grid (TraceAOCS kFlagNoiseGrid): (50r) fixed on (switches removed). Both act only with a partial Broad Ray Rate.
			if (!aoCbFault.empty())
				RtErrorLine("Temporal Checkerboard Reconstruction was switched off for this session", aoCbFault);
			ImGui::Separator();
			ImGui::SliderFloat("Detail Ray Length", &settings.AODetailLength, kAODetailLengthMin, kAODetailLengthMax, "%.0f units");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("How close an object has to be to count as fine detail (Detail Strength); farther ones count for Strength.");
				ImGui::Text("  Default 20 (about 28 cm). At most half the Ray Length.");
			}
			// (49a) S1 RT Specular Occlusion: (50b) moved here from the page.
			ImGui::BeginDisabled(!settings.AO);
			ImGui::Checkbox("RT Specular Occlusion", &settings.AOSpecOcc);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("On (default): the AO rays also note which way each spot is open, and the environment reflection (cubemap) is darkened");
				ImGui::Text("  by how much of the reflected direction is blocked, not just by how dark the AO is overall: shiny floors along walls,");
				ImGui::Text("  under tables, in doorways and inside armour folds stop glowing, while reflections that point into the open stay bright.");
				ImGui::Text("Only where RTAO is traced (about 1.4 m around each surface) and only the cubemap part (SSRT's own reflections are");
				ImGui::Text("  unchanged); rough surfaces keep the old darkening. Off: exactly as before (the composite is rebuilt once).");
			}
			ImGui::BeginDisabled(!settings.AOSpecOcc);
			ImGui::SliderFloat("Specular Occlusion Strength", &settings.AOSpecOccStrength, 0.0f, 1.0f, "%.2f");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("1 (default) = the direction-aware darkening where it is trusted; 0 = the old darkening.");
			ImGui::EndDisabled();
			if (!specOccFault.empty())
				RtErrorLine("RT Specular Occlusion was switched off for this session", specOccFault);
			ImGui::EndDisabled();
			// (50b) Retired, always on: (49h) Count Contact Once, (46f) Temporal.
			{
				const char* kBudget[] = { "Blocked (as before)", "Half Open", "Open" };
				settings.AOAlphaBudget = std::clamp(settings.AOAlphaBudget, 0, 2);
				ImGui::Combo("Dense Leaves (alpha budget)", &settings.AOAlphaBudget, kBudget, IM_ARRAYSIZE(kBudget));
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("An AO ray stops checking leaf / cut-out textures after 8 see-through spots (bounded cost). Then it counts as:");
					ImGui::Text("  Blocked (default, as before): dense ivy / bushes may come out too dark.");
					ImGui::Text("  Half Open: half darkened. Open: not darkened (dense foliage may come out too light).");
				}
			}
			// (53c) Steady Detail AO on Characters: the A/B main switch and its two parts (TraceAOCS kFlagOwnNotDynamic / kFlagNearDynamic,
			// RTAOTemporalCS kFlagDetailNearDynamic). Off: 53b exactly.
			ImGui::Checkbox("Steady Detail AO on Characters", &settings.AOSteadyDetail);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("On (default): the fine AO on people's skin and clothes keeps its history like the walls around them, so it stops");
				ImGui::Text("  breaking up into small boiling blotches when a character walks or runs.");
				ImGui::Text("Before, any AO ray that touched a character marked the spot as \"something moving here\" and threw its history");
				ImGui::Text("  away every frame, even when the ray only touched the character's own body (the other leg, an arm).");
				ImGui::Text("Off: exactly as 53b. Costs nothing (no extra rays).");
			}
			ImGui::BeginDisabled(!settings.AOSteadyDetail);
			ImGui::Indent();
			ImGui::Checkbox("Own Body Is Not a Moving Occluder", &settings.AOSteadyOwnBody);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("A ray from a character's skin that hits the same character (the other leg, an arm, hair) no longer counts as");
				ImGui::Text("  \"something moving\": the body moves together with the skin, so its old AO is still right after following the motion.");
				ImGui::Text("  Other people and moving objects (doors, carts) still count.");
			}
			ImGui::Checkbox("Only Near Hits Shorten the Detail History", &settings.AOSteadyNearHits);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("The fine AO (the short rays) throws its history away only when the moving thing is within the Detail Ray Length.");
				ImGui::Text("  A character passing farther away still refreshes the broad AO at once, but no longer roughens the fine AO.");
			}
			ImGui::Unindent();
			ImGui::EndDisabled();
			if (!aoExtrasFault.empty())
				RtErrorLine("Fine Detail could not start (RTAO is off this session)", aoExtrasFault);
			ImGui::EndDisabled();
			ImGui::TreePop();
		}

		if (ImGui::TreeNodeEx("Diagnostics")) {
			ImGui::BeginDisabled(!settings.AO);
			{
				const char* views[] = { "Off", "Raw RTAO (broad)", "Filtered RTAO (broad)", "RTAO vs SSGI (split)", "Raw Detail", "Filtered Detail", "Final AO",
					"Smooth Normals: Confidence", "Smooth Normals: Ns", "Smooth Normals: Ng", "Specular Occlusion" };  // (48o) "Temporal v2: History" removed
				static_assert(IM_ARRAYSIZE(views) == static_cast<int>(AODebugView::Count));
				int view = static_cast<int>(aoDebugView);
				if (ImGui::Combo("AO Debug View", &view, views, IM_ARRAYSIZE(views)))
					aoDebugView = static_cast<AODebugView>(std::clamp(view, 0, static_cast<int>(AODebugView::Count) - 1));
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("Raw RTAO: this frame's rays (white = open, black = blocked); blue tint = not traced (SSGI's AO there).");
					ImGui::Text("Filtered RTAO: after the blur (and the history), as it enters the mix.");
					ImGui::Text("RTAO vs SSGI (split): the real picture; left half with RTAO, right half with Screen Space GI's AO as before.");
					ImGui::Text("Raw RTAO shows the long rays' far part (orange = its near part was blocked: the detail term covers that");
					ImGui::Text("  direction); Raw / Filtered Detail = the short rays (open share) and their filtered result;");
					ImGui::Text("  Final AO = what the lighting gets (white = no darkening).");
					ImGui::Text("(47k) Smooth Normals: Confidence = green where last frame's smooth normal is used (brighter = more trusted),");
					ImGui::Text("  red = fell back to the smoothed depth direction, blue = no data (sky, just uncovered, off screen, first frame);");
					ImGui::Text("  Ns = the direction the AO rays are built around, Ng = the flat facet direction (colours: x red, y green, z blue).");
					ImGui::Text("(49a) Specular Occlusion (RT Specular Occlusion on): how much of the cubemap reflection is kept (white = all,");
					ImGui::Text("  black = none; Strength 1); blue tint = no bent-normal data there (the old darkening applies).");
					ImGui::Text("Not saved.");
				}
			}
			ImGui::EndDisabled();
			if (AOOn() && settings.Enabled) {
				if (Util::IsInterior()) {
					const auto& sc = scene.GetStats();
					if (!AOInteriorsOn())
						ImGui::TextDisabled("Indoors: not traced (Indoors Too is off).");
					else
						ImGui::Text("Indoors: %s, %u shapes; mode %s; fade-in %.0f %%", sc.interior ? (scene.HasCoverage() ? "interior captured" : "capturing the interior") : "interior not captured",
							sc.interiorShapes, settings.AOModeInterior == static_cast<int>(AOModeKind::Darker) ? "darker of both" : "RTAO + SSGI contact AO",
							static_cast<double>(fade * aoRamp) * 100.0);
				}
				const auto& rt = backend.GetStats();
				auto* timers = Util::GpuPassTimers::GetSingleton();
				ImGui::Text("This frame: %s; rays %.2f ms GPU (%s per frame), filter %.2f ms, game queue waiting %.2f ms; leaves / cut-outs tested %s",
					aoComposited ? "mixed in" : "not used", std::max(rt.lastAOGpuMs, 0.0f),
					rt.aoRaysPerFrame >= 0 ? std::format("{:.2f} M", static_cast<double>(rt.aoRaysPerFrame) / 1e6).c_str() : "?",
					std::max(timers->LastSampleMs(Util::GpuBucket::RayTracingAO), 0.0f), std::max(timers->LastSampleMs(Util::GpuBucket::RayTracingAOSync), 0.0f),
					rt.aoAlphaLastFrame ? "yes" : "no");
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text("GPU times are the last samples (the D3D11 ones only while the Performance Overlay or an F7 trace runs).");
				static constexpr const char* kFilters[] = { "quarter resolution (46s)", "quarter resolution", "full resolution" };
				const std::string detailText = aoLastDetailRays > 0 ? std::format("{} rays x {:.0f} units", aoLastDetailRays, aoLastDetailLength) : std::string("off");
				ImGui::Text("Filter: %s; fine detail %s", aoLastFilter >= 0 ? kFilters[std::clamp(aoLastFilter, 0, 2)] : "-", detailText.c_str());
			} else {
				ImGui::TextDisabled("Not tracing ambient occlusion right now.");
			}
			// (50p) Capture RTAO Frames.
			ImGui::Spacing();
			DrawAOCapture();
			ImGui::TreePop();
		}
		ImGui::TreePop();
	}
	ImGui::PopID();
}

void RayTracing::DrawPointCapture()
{
	// Capture Shadow Pipeline Frames: N consecutive frames of the point-light shadow pipeline (the trace's result, the denoiser's inputs and
	// outputs, the light table and tags, the presented frame) for the offline replay tool.
	using CS = RayTracingPointCapture::Capture::State;
	const CS state = pointCapture.GetState();
	const bool busy = pointCapture.Busy();
	ImGui::BeginDisabled(busy);
	ImGui::SliderFloat("Capture Duration", &pointCaptureDuration, 0.5f, 5.0f, "%.1f s", ImGuiSliderFlags_AlwaysClamp);  // (50k)
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("Game time to record: consecutive frames are captured until their frame times add up to this (a whole flicker cycle).");
		ImGui::Text("  Capture Frame Cap stops it earlier if needed.");
	}
	ImGui::SliderInt("Capture Frame Cap", &pointCaptureFrames, 4, static_cast<int>(RayTracingPointCapture::Capture::kMaxFrames), "%d", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat("Capture Start Delay", &pointCaptureDelay, 0.0f, 5.0f, "%.1f s", ImGuiSliderFlags_AlwaysClamp);
	ImGui::EndDisabled();
	const std::uint64_t perFrame = PointCaptureBytesPerFrame();
	const std::uint32_t expectedFrames = RayTracingPointCapture::Capture::ExpectedFrames(static_cast<std::uint32_t>(pointCaptureFrames), pointCaptureDuration);  // (50k)
	const double totalGb = static_cast<double>(perFrame) * expectedFrames / 1e9;
	if (!busy) {
		ImGui::BeginDisabled(sunCapture.Busy() || aoCapture.Busy());  // (50p) one capture at a time
		const bool pressed = ImGui::Button("Capture Shadow Pipeline Frames");
		ImGui::EndDisabled();
		if (pressed) {
			json header;
			header["what"] = "Point Light Shadows pipeline capture (50h)";
			header["duration_s"] = pointCaptureDuration;  // (50k) frames until this much game time is covered (frame_time_ms_engine per record)
			header["frame_cap"] = pointCaptureFrames;
			header["ray_tracing"] = DescribeJson();
			header["denoiser_effective"] = EffectivePointDenoiser();
			header["render_size"] = { pending.width, pending.height };
			header["output_size"] = { globals::state->screenSize.x, globals::state->screenSize.y };
			header["interior"] = Util::IsInterior();
			pointCaptureError.clear();
			if (!pointCapture.Start(static_cast<std::uint32_t>(pointCaptureFrames), pointCaptureDelay, perFrame, std::move(header), pointCaptureError, pointCaptureDuration))
				logger::warn("[RayTracing] Point-light capture not started: {}", pointCaptureError);
		}
	} else if (state == CS::Armed || state == CS::Capturing) {
		if (ImGui::Button("Stop Capture"))
			pointCapture.Stop("stopped from the menu");
	} else {
		ImGui::TextDisabled("Writing the files...");
	}
	ImGui::SameLine();
	ImGui::TextDisabled("about %.0f MB per frame, ~%u frames at the current frame rate, %.1f GB in total", static_cast<double>(perFrame) / 1e6, expectedFrames, totalGb);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("Records the point-light shadow pipeline of the next frames for diagnosis (nothing in the picture changes):");
		ImGui::Text("  what the ray tracer found per pixel and light, which lights it picked, the denoiser's inputs and outputs, the light table,");
		ImGui::Text("  what Lighting was given, and the finished frame as a picture.");
		ImGui::Text("Press it, close this menu, and turn the camera quickly left and right where the problem shows (about 2 s).");
		ImGui::Text("  Capturing starts the Start Delay after the menu closes; the game stutters while it captures and writes (expected).");
		ImGui::Text("Files: Documents\\My Games\\Skyrim Special Edition\\SKSE\\CommunityShaders\\Capture\\pl-<date-time>. Needs twice the size shown free.");
	}
	const std::string line = pointCapture.StatusLine();
	if (!pointCaptureError.empty() && !busy)
		ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.3f, 1.0f), "Not started: %s", pointCaptureError.c_str());
	else if (!line.empty())
		ImGui::TextWrapped("%s", line.c_str());
}

void RayTracing::DrawAOCapture()
{
	// Capture RTAO Frames: a number of consecutive rendered frames of the RTAO pipeline (packed: the raw rays and the long ray's blocker, every
	// filter stage, the other filter path on the same rays; the geometry inputs on the first frame and after a camera move; the settings and
	// camera; a presented frame every 16th). One capture at a time (the point / sun ones too).
	using CS = RayTracingPointCapture::Capture::State;
	const CS state = aoCapture.GetState();
	const bool busy = aoCapture.Busy();
	const bool otherBusy = pointCapture.Busy() || sunCapture.Busy();
	ImGui::BeginDisabled(busy);
	ImGui::SliderInt("RTAO Capture Frames", &aoCaptureFrames, 16, 256, "%d", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("Consecutive rendered frames to record (default 96). Every frame is kept even though the game stutters while it records:");
		ImGui::Text("  the noise pattern repeats every 64 frames and the history settles over many frames, so the record must be unbroken.");
	}
	ImGui::SliderFloat("RTAO Capture Start Delay", &aoCaptureDelay, 0.0f, 5.0f, "%.1f s", ImGuiSliderFlags_AlwaysClamp);
	ImGui::EndDisabled();
	const std::uint32_t frames = static_cast<std::uint32_t>(std::clamp(aoCaptureFrames, 16, 256));
	const std::uint64_t perFrame = AOCaptureBytesPerFrame();
	const double totalGb = static_cast<double>(AOCaptureBytesTotal(frames)) / 1e9;
	const bool aoRunning = AOOn() && settings.Enabled;
	if (!busy) {
		ImGui::BeginDisabled(otherBusy || !aoRunning);
		if (ImGui::Button("Capture RTAO Frames")) {
			json header;
			header["what"] = "RTAO pipeline capture (50p, slim format)";
			header["frames_wanted"] = frames;
			header["image_every"] = kAOCapImageEvery;
			header["ray_tracing"] = DescribeJson();
			header["render_size"] = { aoWidth, aoHeight };
			header["output_size"] = { globals::state->screenSize.x, globals::state->screenSize.y };
			header["interior"] = Util::IsInterior();
			header["format_note"] =
				"frameNNN/frame.json lists every texture: file, register (u0 - u3 = Pack0 - Pack3, copied after the composite; t0 - t2 + x0 = the "
				"geometry set, only where geometry_recorded is true), DXGI format, width x height (render size), rows tightly packed, top row first. "
				"The packs' layout is in each frame's note (RTAOCapturePackCS.hlsl). cb0_AOCompositeCB.bin = the filter / composite constants "
				"(RayTracing.h AOCompositeCB), cb1_AOTraceConstants.bin = the trace's root constants (Backend.h AOTraceConstants). A record with "
				"denoised = false is a frame without the RTAO filter (frame_end says why). final.png on every image_every-th record. tools\\aocap reads it.";
			aoCaptureError.clear();
			aoCapture.SetImageEvery(kAOCapImageEvery);
			if (!aoCapture.Start(frames, aoCaptureDelay, AOCaptureBytesTotal(frames) / frames, std::move(header), aoCaptureError))
				logger::warn("[RayTracing] RTAO capture not started: {}", aoCaptureError);
		}
		ImGui::EndDisabled();
	} else if (state == CS::Armed || state == CS::Capturing) {
		if (ImGui::Button("Stop RTAO Capture"))
			aoCapture.Stop("stopped from the menu");
	} else {
		ImGui::TextDisabled("Writing the files...");
	}
	ImGui::SameLine();
	ImGui::TextDisabled("about %.0f MB per frame, %.1f GB for %u frames", static_cast<double>(perFrame) / 1e6, totalGb, frames);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("Records the ray-traced AO of the next frames for diagnosis (the AO itself does not change):");
		ImGui::Text("  the rays' raw result and where the long ray hit something, which pixels traced the long ray, every blur / history");
		ImGui::Text("  stage, the other blur (quarter or full resolution) on the same rays, the depth and normals (first frame and after a");
		ImGui::Text("  camera move), and every 16th finished frame as a picture.");
		ImGui::Text("Stand still in front of the flickering spot, press it, close this menu and wait until the line below says Done. RT");
		ImGui::Text("  Specular Occlusion pauses during the capture (its data texture is borrowed); the game stutters meanwhile (expected).");
		ImGui::Text("Files: Documents\\My Games\\Skyrim Special Edition\\SKSE\\CommunityShaders\\Capture\\ao-<date-time>. Needs twice the size shown free.");
	}
	const std::string line = aoCapture.StatusLine();
	if (!busy && otherBusy)
		ImGui::TextDisabled("Another capture (point lights or sun) is running.");
	else if (!busy && !aoRunning)
		ImGui::TextDisabled("Available while RT ambient occlusion runs.");
	if (!aoCaptureError.empty() && !busy)
		ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.3f, 1.0f), "Not started: %s", aoCaptureError.c_str());
	else if (!line.empty())
		ImGui::TextWrapped("%s", line.c_str());
}
