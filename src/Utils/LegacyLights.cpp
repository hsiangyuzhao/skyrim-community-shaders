// TEMPORARY (S2.1 only; DELETE IN S2.2 together with the Mirror Check). tools/screfrender/s21-definitions.md S21.0 / S21.4.
// The frozen pre-S2.1 light code (LegacyLights.h): the statements are those of LightLimitFix.cpp / PointLights.cpp at cd27bce70, with only
// the member prefix and the parameters that were locals of UpdateLights changed. Do not edit except to delete.

#include "Utils/LegacyLights.h"

#if !defined(LEGACYLIGHTS_A2_ONLY)
#include "Globals.h"
#include "Features/Upscaling/WorldCamera.h"  // (54o) the one world-camera read
#include "State.h"
#endif

namespace LegacyLights
{
#if !defined(LEGACYLIGHTS_A2_ONLY)
	static float OrdinaryLodDimmer(const RE::BSLight* a_light);
#endif

	void A2::Begin(std::chrono::steady_clock::time_point a_now, bool a_presenceOn)
	{
		const bool presenceOn = a_presenceOn;
		const auto presenceNow = a_now;
		const double presenceDt = presenceLast.time_since_epoch().count() != 0 ? std::chrono::duration<double>(presenceNow - presenceLast).count() : 1e9;
		presenceLast = presenceNow;
		if (++presenceFrame == 0)
			presenceFrame = 1;
		// No fades (copies cleared, every light at its lodDimmer): just switched on, after a pause / loading screen, on an interior / worldspace
		// change, or a jump of the player (fast travel within a worldspace).
		presenceSnap = !presenceWasOn || !(presenceDt <= LightLimitFix::kPresenceGapSeconds);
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
			if ((cell != presenceCell && (interior || presenceInterior)) || world != presenceWorld || !(playerPos.GetDistance(presencePlayer) <= LightLimitFix::kPresenceJumpUnits))
				presenceSnap = true;
			presenceCell = cell;
			presenceWorld = world;
			presenceInterior = interior;
			presencePlayer = playerPos;
		}
		presenceWasOn = presenceOn;
		if (!presenceOn && !presence.empty())
			presence.clear();
		presenceAlpha = presenceSnap ? 1.0f : static_cast<float>(1.0 - std::exp(-std::clamp(presenceDt, 0.0, LightLimitFix::kPresenceGapSeconds) / LightLimitFix::kPresenceSeconds));
	}

	Presence* A2::Touch(const RE::BSLight* a_light, const RE::NiLight* a_niLight, bool& o_fresh)
	{
		Presence* p = &presence[a_light];
		o_fresh = p->niLight != a_niLight;
		if (o_fresh) {
			*p = Presence{};
			p->niLight = a_niLight;
		}
		return p;
	}

	bool A2::Step(Presence* p, bool a_fresh, LightData& io_light, const RE::NiLight* a_niLight, float a_lod, bool a_lit, bool a_classified, bool a_dynamic, bool& o_fading)
	{
		using LightFlags = LightLimitFix::LightFlags;
		auto& light = io_light;
		const auto* niLight = a_niLight;
		const bool presenceFresh = a_fresh;
		o_fading = false;
		// (53q) A2: the light's lodDimmer smoothed (static lights), its last lit look kept for the frames it reads as faded out.
		if (!p->classified) {
			if (a_classified) {
				p->classified = true;
				p->dynamic = a_dynamic;
			}
		}
		const RE::NiPoint3 anchor = niLight->parent ? niLight->parent->world.translate : niLight->world.translate;
		const bool moved = !presenceFresh && !(anchor.GetDistance(p->anchor) <= LightLimitFix::kPresenceMoveUnits);
		p->anchor = anchor;
		const float lod = a_lod;  // (53s) the same value FillLightData used
		float target = 0.0f;
		if (a_lit && std::isfinite(lod) && lod > 1e-3f) {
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
		if (!p->hasData)
			return false;
		light.fade = p->data.fade * p->level;
		if (std::abs(p->level - target) > 0.01f * std::max(target, 0.05f))
			o_fading = true;
		return true;
	}

	void A2::Copies(std::vector<Copy>& o_copies)
	{
		o_copies.clear();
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
			if (!(p.level >= LightLimitFix::kPresenceDrop)) {
				it = presence.erase(it);
				continue;
			}
			Copy c;
			c.light = it->first;
			c.data = p.data;
			c.level = p.level;
			c.pos = p.pos;
			c.portalStrict = p.portalStrict;
			c.roomCount = p.roomCount;
			c.rooms = p.rooms;
			o_copies.push_back(c);
			++it;
		}
	}

	float A2::Share(const RE::BSLight* a_light, bool a_enabled) const
	{
		if (!a_enabled || !presenceWasOn)
			return -1.0f;
		const auto it = presence.find(a_light);
		if (it == presence.end() || !it->second.hasData)
			return 0.0f;  // new to the lists (or never lit): it fades in from 0 at its next update
		const auto& p = it->second;
		if (p.dynamic || !(p.target > 1e-3f) || !std::isfinite(p.level))
			return 1.0f;  // passes through, or fading out (nothing to follow upward)
		return std::clamp(p.level / p.target, 0.0f, 1.0f);
	}

#if !defined(LEGACYLIGHTS_A2_ONLY)  // (S2.1-fix) screplay selftest-lights compiles only the A2 statements above (a guard, no statement changed)
	namespace
	{
		/// PointLights.cpp:305-314 at cd27bce70.
		__declspec(noinline) void CollectUnsafe(RE::ShadowSceneNode* a_node, std::vector<RE::BSLight*>& o_lights)
		{
			for (auto& e : a_node->GetRuntimeData().activeLights)
				if (e)
					o_lights.push_back(e.get());
			for (auto& e : a_node->GetRuntimeData().activeShadowLights)
				if (e)
					o_lights.push_back(e.get());
		}

		bool Collect(RE::ShadowSceneNode* a_node, std::vector<RE::BSLight*>* o_lights)
		{
			__try {
				CollectUnsafe(a_node, *o_lights);
				return true;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}
	}

	bool WalkLists(std::vector<RE::BSLight*>& o_lights)
	{
		o_lights.clear();
		auto* smState = globals::game::smState;
		auto* node = smState ? smState->shadowSceneNode[0] : nullptr;
		return node && Collect(node, &o_lights);
	}


	float EffectiveLodDimmer(RE::BSLight* a_light)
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

	static float OrdinaryLodDimmer(const RE::BSLight* a_light)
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
			const auto cam = UpscalingCamera::GetWorldCamera().frameBuffer->GetCameraPosAdjust(0);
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
#endif  // !LEGACYLIGHTS_A2_ONLY
}
