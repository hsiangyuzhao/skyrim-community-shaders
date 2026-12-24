#include "Utils/LightKinds.h"

#include "Features/InverseSquareLighting/Common.h"
#include "Globals.h"
#include "TruePBR/BSLightingShaderMaterialPBR.h"

namespace Util::LightRegistry
{
	namespace
	{
		using LightKind::Emitter;
		using LightKind::Facts;
		using LightKind::Kind;
		using LightKind::Source;

		double NowMs()
		{
			static const double toMs = [] {
				LARGE_INTEGER f;
				QueryPerformanceFrequency(&f);
				return 1000.0 / static_cast<double>(f.QuadPart);
			}();
			LARGE_INTEGER t;
			QueryPerformanceCounter(&t);
			return static_cast<double>(t.QuadPart) * toMs;
		}

		bool ReadLight(const RE::BSLight* a_light, RE::NiLight** o_niLight, RE::TESObjectREFR** o_owner)
		{
			__try {
				auto* light = a_light->light.get();
				*o_niLight = light;
				*o_owner = light ? light->GetUserData() : nullptr;
				return light != nullptr;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}

		// ---- actors ----

		constexpr int kMaxParents = 64;
		struct Parents
		{
			const RE::NiAVObject* node[kMaxParents];
			int count = 0;
			[[nodiscard]] bool Has(const RE::NiAVObject* a_node) const
			{
				return a_node && std::find(node, node + count, a_node) != node + count;
			}
		};

		void ReadParents(const RE::NiAVObject* a_object, Parents& o_parents)
		{
			for (const auto* node = a_object->parent; node && o_parents.count < kMaxParents; node = node->parent)
				o_parents.node[o_parents.count++] = node;
		}

		bool OnRoot(const Parents& a_parents, const RE::NiAVObject* a_root)
		{
			// A light an effect hangs on the actor has at most one node of its own in between.
			return a_root && a_parents.count > 0 && (a_parents.node[0] == a_root || (a_parents.count > 1 && a_parents.node[1] == a_root));
		}

		/// The 3D of the hit effects on an actor and the art each was made from.
		struct HitArt
		{
			static constexpr int kMax = 64;
			const RE::NiAVObject* root[kMax];
			const RE::BGSArtObject* art[kMax];
			int count = 0;
		};
		void ReadHitArt(const RE::Actor* a_actor, HitArt& o_art)
		{
			auto* lists = RE::ProcessLists::GetSingleton();
			if (!lists)
				return;
			lists->ForEachModelEffect([&](RE::ModelReferenceEffect* a_effect) {
				if (a_effect->artObject3D && a_effect->target.get().get() == a_actor) {
					o_art.root[o_art.count] = a_effect->artObject3D.get();
					o_art.art[o_art.count] = a_effect->artObject;
					++o_art.count;
				}
				return o_art.count < HitArt::kMax ? RE::BSContainer::ForEachResult::kContinue : RE::BSContainer::ForEachResult::kStop;
			});
		}

		bool IsLightEffect(const RE::ActiveEffect* a_effect)
		{
			static const std::uintptr_t table = REL::Relocation<std::uintptr_t>(RE::VTABLE_LightEffect[0]).address();
			return *reinterpret_cast<const std::uintptr_t*>(a_effect) == table;
		}

		void ReadBiped(const RE::BSTSmartPointer<RE::BipedAnim>& a_biped, const Parents& a_parents, LightKind::ActorFacts& o_facts)
		{
			if (!a_biped)
				return;
			for (const auto& object : a_biped->objects) {
				if (!object.item || !a_parents.Has(object.partClone.get()))
					continue;
				if (object.item->GetFormType() == RE::FormType::Light)
					o_facts.heldLight = true;
				else
					o_facts.equipment = true;
			}
		}

		__declspec(noinline) void ReadActorUnsafe(const RE::BSLight* a_light, RE::Actor* a_actor, const HitArt& a_hits, LightKind::ActorFacts& o_facts)
		{
			const RE::NiLight* light = a_light->light.get();
			Parents parents;
			ReadParents(light, parents);

			const RE::NiAVObject* underArt = nullptr;
			const RE::BGSArtObject* art = nullptr;
			for (int i = 0; i < a_hits.count; ++i) {
				if (parents.Has(a_hits.root[i])) {
					underArt = a_hits.root[i];
					art = a_hits.art[i];
				}
			}

			if (auto* target = a_actor->AsMagicTarget()) {
				if (auto* effects = target->GetActiveEffectList()) {
					for (const auto* effect : *effects) {
						if (!effect || !IsLightEffect(effect))
							continue;
						const auto* setting = effect->effect ? effect->effect->baseEffect : nullptr;
						if (static_cast<const RE::LightEffect*>(effect)->light.get() == light ||
							(art && setting && (setting->data.hitEffectArt == art || setting->data.castingArt == art)))
							o_facts.lightEffect = true;
					}
				}
			}

			const RE::NiAVObject* roots[2] = { a_actor->Get3D(false), a_actor->Get3D(true) };
			for (const auto* caster : a_actor->GetActorRuntimeData().magicCasters) {
				if (!caster)
					continue;
				if (caster->light.get() == a_light || parents.Has(caster->magicNode))
					o_facts.caster = true;
				if (const auto* enchantment = static_cast<const RE::WeaponEnchantmentController*>(caster->weaponEnchantmentController)) {
					const auto* root = enchantment->attachRoot.get();
					o_facts.equipment |= root != roots[0] && root != roots[1] && parents.Has(root);
				}
			}

			ReadBiped(a_actor->GetBiped(false), parents, o_facts);
			if (a_actor->IsPlayerRef())
				ReadBiped(a_actor->GetBiped(true), parents, o_facts);

			o_facts.statusProof = underArt || OnRoot(parents, roots[0]) || OnRoot(parents, roots[1]);
		}

		// ---- the light itself ----

		RE::TESObjectLIGH* LighOf(const RE::NiLight* a_light)
		{
			// Inverse Square Lighting notes the LIGH of every light the game makes.
			const auto* ext = ISLCommon::RuntimeLightDataExt::Get(const_cast<RE::NiLight*>(a_light));
			if (ext->flags.none(LightLimitFix::LightFlags::Initialised))
				return nullptr;
			auto* form = RE::TESForm::LookupByID(ext->lighFormId);
			return form ? form->As<RE::TESObjectLIGH>() : nullptr;
		}

		bool IsEditorMarker(RE::NiAVObject* a_root)
		{
			const auto* bsx = a_root ? a_root->GetExtraData<RE::BSXFlags>("BSX") : nullptr;
			return bsx && (bsx->value & static_cast<std::int32_t>(RE::BSXFlags::Flag::kEditorMarker));
		}

		bool OwnerFollowsSky(const RE::TESObjectREFR* a_ref)
		{
			const auto* extra = a_ref->extraList.GetByType<RE::ExtraEmittanceSource>();
			return extra && extra->source && extra->source->GetFormType() == RE::FormType::Region;
		}

		__declspec(noinline) void ReadFactsUnsafe(RE::BSLight* a_light, RE::TESObjectREFR* a_owner, Facts& o)
		{
			const RE::NiLight* light = a_light->light.get();
			o.radius = light->GetLightRuntimeData().radius.x;
			o.projected = a_light->IsShadowLight();
			o.spot = o.projected && static_cast<RE::BSShadowLight*>(a_light)->IsSpotLight();
			o.owner = a_owner != nullptr;
			auto* player = RE::PlayerCharacter::GetSingleton();
			const auto* cell = a_owner ? a_owner->GetParentCell() : nullptr;
			if (!cell && player)
				cell = player->GetParentCell();
			o.interior = cell && cell->IsInteriorCell();

			RE::TESObjectLIGH* ligh = nullptr;
			if (a_owner) {
				o.actor = a_owner->GetFormType() == RE::FormType::ActorCharacter;
				o.followsSky = OwnerFollowsSky(a_owner);
				if (auto* base = a_owner->GetBaseObject()) {
					const auto type = base->GetFormType();
					o.transient = type == RE::FormType::Projectile || type == RE::FormType::Explosion || type == RE::FormType::Hazard;
					if (type == RE::FormType::Light) {
						ligh = static_cast<RE::TESObjectLIGH*>(base);
						const char* model = ligh->GetModel();
						o.bodyless = !model || !*model || IsEditorMarker(a_owner->Get3D());
						o.ownModel = !o.bodyless;
					}
				}
			}
			if (!ligh)
				ligh = LighOf(light);
			o.flickers = ligh && !ligh->GetNoFlicker();
			o.readable = true;
		}

		bool ReadFacts(RE::BSLight* a_light, RE::TESObjectREFR* a_owner, Facts* o_facts)
		{
			__try {
				ReadFactsUnsafe(a_light, a_owner, *o_facts);
				return true;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				o_facts->readable = false;
				return false;
			}
		}

		bool ReadActor(const RE::BSLight* a_light, RE::Actor* a_actor, const HitArt* a_hits, LightKind::ActorFacts* o_facts)
		{
			__try {
				ReadActorUnsafe(a_light, a_actor, *a_hits, *o_facts);
				return true;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				*o_facts = {};
				return false;
			}
		}

		/// The player's own 3D in first person has no user data of its own.
		RE::TESObjectREFR* PlayerAbove(const RE::NiLight* a_light)
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			if (!player)
				return nullptr;
			__try {
				const RE::NiAVObject* roots[2] = { player->Get3D(false), player->Get3D(true) };
				for (const RE::NiAVObject* node = a_light->parent; node; node = node->parent)
					if (node == roots[0] || node == roots[1])
						return player;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
			}
			return nullptr;
		}

		// ---- surfaces ----

		struct Shape
		{
			Emitter emitter;
			float center[3];
			float radius;
		};
		constexpr int kMaxShapes = 256;
		constexpr int kMaxNodes = 8192;
		struct Walk
		{
			Shape shapes[kMaxShapes];
			int count = 0;
			int nodes = 0;
			bool waiting = false;  ///< a particle system it uses is not loaded yet
			bool shared = false;   ///< in the one instance of a particle system: its own hidden flags say nothing about the node that uses it
		};

		void ReadSurface(RE::BSGeometry* a_geometry, LightKind::SurfaceFacts& o)
		{
			const auto type = a_geometry->GetType().get();
			o.particles = type == RE::BSGeometry::Type::kParticles || type == RE::BSGeometry::Type::kStripParticles;
			auto& data = a_geometry->GetGeometryRuntimeData();
			auto* shader = data.properties[RE::BSGeometry::States::kEffect].get();
			if (!shader)
				return;
			if (netimmerse_cast<RE::BSEffectShaderProperty*>(shader)) {
				o.effectShader = true;
				const auto* alpha = static_cast<RE::NiAlphaProperty*>(data.properties[RE::BSGeometry::States::kProperty].get());
				o.additive = alpha && alpha->GetAlphaBlending() && alpha->GetDestBlendMode() == RE::NiAlphaProperty::AlphaFunction::kOne;
				return;
			}
			auto* lighting = netimmerse_cast<RE::BSLightingShaderProperty*>(shader);
			if (!lighting || !lighting->material)
				return;
			using F = RE::BSShaderProperty::EShaderPropertyFlag;
			o.lightingShader = true;
			o.ownEmit = lighting->flags.any(F::kOwnEmit);
			o.external = lighting->flags.any(F::kExternalEmittance);
			const auto feature = lighting->material->GetFeature();
			o.glowMap = feature == RE::BSShaderMaterial::Feature::kGlowMap;
			o.pbr = lighting->flags.any(F::kVertexLighting) && feature == RE::BSShaderMaterial::Feature::kDefault;  // TruePBR.cpp's mark
			if (o.pbr) {
				const auto& texture = static_cast<BSLightingShaderMaterialPBR*>(lighting->material)->emissiveTexture;
				o.pbrEmission = texture && texture != globals::game::graphicsState->GetRuntimeData().defaultTextureBlack;
			}
			if (const auto* color = lighting->emissiveColor)
				o.emission = std::max({ color->red, color->green, color->blue }) * lighting->emissiveMult;
		}

		void WalkObject(RE::NiAVObject* a_object, Walk& io_walk);

		/// An add-on node shows a particle system: a copy of the model below the node, or the one instance of it all such nodes share.
		void WalkAddon(RE::BSValueNode* a_node, Walk& io_walk)
		{
			auto* handler = RE::TESDataHandler::GetSingleton();
			// (CommonLib declares the two members but leaves them out of its struct.) The add-on's number, the shared system.
			const auto number = REL::RelocateMember<std::uint32_t>(a_node, 0x12C, 0x154);
			const auto& system = REL::RelocateMember<RE::NiPointer<RE::BSMasterParticleSystem>>(a_node, 0x130, 0x158);
			const auto& addons = handler->addonNodes;
			if (number >= addons.capacity())
				return;
			const auto* addon = addons[static_cast<std::uint16_t>(number)];
			if (!addon)
				return;
			const bool shared = (static_cast<std::uint32_t>(addon->data.flags.underlying()) & 1u) != 0;
			if (!shared) {
				io_walk.waiting |= a_node->GetChildren().empty();  // the copy is walked as the node's child
				return;
			}
			auto* master = system.get();
			if (!master || master->GetChildren().empty()) {
				io_walk.waiting = true;
				return;
			}
			// Its particles stand wherever the nodes using it are: this node's place counts, not theirs.
			const int before = io_walk.count;
			io_walk.shared = true;
			for (auto& child : master->GetChildren())
				if (child)
					WalkObject(child.get(), io_walk);
			io_walk.shared = false;
			bool flame = false;
			for (int i = before; i < io_walk.count; ++i)
				flame |= io_walk.shapes[i].emitter == Emitter::Flame;
			io_walk.count = before;
			if (flame && io_walk.count < kMaxShapes) {
				const auto& p = a_node->world.translate;
				io_walk.shapes[io_walk.count++] = { Emitter::Flame, { p.x, p.y, p.z }, 0.0f };
			}
		}

		void WalkObject(RE::NiAVObject* a_object, Walk& io_walk)
		{
			if (++io_walk.nodes > kMaxNodes || io_walk.count >= kMaxShapes || (!io_walk.shared && a_object->GetFlags().any(RE::NiAVObject::Flag::kHidden)))
				return;
			if (auto* geometry = a_object->AsGeometry()) {
				LightKind::SurfaceFacts facts;
				ReadSurface(geometry, facts);
				Emitter emitter;
				if (!LightKind::EmitterOf(facts, emitter))
					return;
				const auto& bound = geometry->GetModelData().modelBound;
				const auto p = emitter == Emitter::Flame ? geometry->world.translate : geometry->world * bound.center;
				io_walk.shapes[io_walk.count++] = { emitter, { p.x, p.y, p.z }, emitter == Emitter::Flame ? 0.0f : std::abs(bound.radius * geometry->world.scale) };
				return;
			}
			auto* node = a_object->AsNode();
			if (!node)
				return;
			if (auto* addon = netimmerse_cast<RE::BSValueNode*>(node))
				WalkAddon(addon, io_walk);
			for (auto& child : node->GetChildren())
				if (child)
					WalkObject(child.get(), io_walk);
		}

		/// False: no 3D yet, or not placed yet.
		__declspec(noinline) bool WalkReferenceUnsafe(RE::TESObjectREFR* a_ref, Walk& o_walk, RE::NiTransform& o_root)
		{
			auto* root = a_ref->Get3D();
			if (!root || !(root->world.scale > 0.0f))
				return false;
			if (auto* node = root->AsNode()) {  // (the root itself may be hidden: the whole object is, for a moment)
				if (auto* addon = netimmerse_cast<RE::BSValueNode*>(node))
					WalkAddon(addon, o_walk);
				for (auto& child : node->GetChildren())
					if (child)
						WalkObject(child.get(), o_walk);
			} else {
				WalkObject(root, o_walk);
			}
			o_root = root->world;
			return true;
		}
		bool WalkReference(RE::TESObjectREFR* a_ref, Walk* o_walk, RE::NiTransform* o_root)
		{
			__try {
				return WalkReferenceUnsafe(a_ref, *o_walk, *o_root);
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}

		bool ReadPlace(RE::TESObjectREFR* a_ref, RE::NiTransform* o_root, bool* o_sky)
		{
			__try {
				const auto* root = a_ref->Get3D();
				if (!root)
					return false;
				*o_root = root->world;
				*o_sky = OwnerFollowsSky(a_ref);
				return true;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}

		enum class Use : std::uint8_t
		{
			Never,  ///< nothing on it can be a source
			Wait,   ///< its 3D is not there yet
			Now
		};
		Use UseOf(RE::TESObjectREFR* a_ref)
		{
			__try {
				if (a_ref->IsDisabled() || a_ref->IsDeleted() || a_ref->GetFormType() == RE::FormType::ActorCharacter)
					return Use::Never;
				auto* base = a_ref->GetBaseObject();
				if (!base)
					return Use::Never;
				auto* model = base->As<RE::TESModel>();
				const char* path = model ? model->GetModel() : nullptr;
				if (!path || !*path)
					return Use::Never;
				return a_ref->Get3D() ? Use::Now : Use::Wait;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return Use::Never;
			}
		}

		void Place(const RE::NiTransform& a_root, const float (&a_local)[3], float (&o_world)[3])
		{
			const auto p = a_root * RE::NiPoint3{ a_local[0], a_local[1], a_local[2] };
			o_world[0] = p.x;
			o_world[1] = p.y;
			o_world[2] = p.z;
		}
	}

	const KindTable::Object* KindTable::ObjectOf(RE::TESObjectREFR* a_owner, std::uint32_t a_frame)
	{
		const auto* base = a_owner->GetBaseObject();
		if (!base)
			return nullptr;
		auto [it, fresh] = objects_.try_emplace(base);
		auto& object = it->second;
		if (fresh) {
			object.firstFrame = object.nextLook = a_frame;
			object.temporary = (base->GetFormID() >> 24) == 0xFF;
		}
		if (object.known || (!fresh && a_frame < object.nextLook))
			return &object;
		object.nextLook = a_frame + kRetryFrames;
		static thread_local Walk walk;
		walk.count = walk.nodes = 0;
		walk.waiting = false;
		RE::NiTransform root;
		if (!WalkReference(a_owner, &walk, &root))
			return &object;
		const auto toLocal = root.Invert();
		object.surfaces.clear();
		for (int i = 0; i < walk.count; ++i) {
			const auto& shape = walk.shapes[i];
			Surface surface{ shape.emitter, {}, shape.radius / root.scale };
			Place(toLocal, shape.center, surface.center);
			object.surfaces.push_back(surface);
		}
		object.known = !walk.waiting || a_frame - object.firstFrame >= kGiveUpFrames;
		return &object;
	}

	void KindTable::Look(RE::BSLight* a_light, Entry& io_entry, std::uint32_t a_frame)
	{
		Facts facts;
		const auto around = io_entry.facts.around;
		const std::uint32_t age = a_frame - io_entry.firstFrame;
		if (!ReadFacts(a_light, io_entry.owner, &facts)) {
			io_entry.nextLook = a_frame + kRetryFrames;
			return;
		}
		facts.around = around;
		if (facts.actor) {
			HitArt hits;
			auto* actor = static_cast<RE::Actor*>(io_entry.owner);
			ReadHitArt(actor, hits);
			if (!ReadActor(a_light, actor, &hits, &facts.onActor))
				facts.readable = false;
			io_entry.nextLook = a_frame + (age < kActorLookFrames ? 1u : kActorRelookFrames);
		} else if (facts.owner && !facts.transient && !facts.bodyless) {
			const auto* object = ObjectOf(io_entry.owner, a_frame);
			facts.objectKnown = object && (object->known || age >= kGiveUpFrames);
			RE::NiTransform root;
			bool sky = false;
			if (object && ReadPlace(io_entry.owner, &root, &sky)) {
				const auto& light = io_entry.niLight->world.translate;
				for (const auto& surface : object->surfaces) {
					facts.objectFlame |= surface.emitter == Emitter::Flame;
					if (surface.emitter != Emitter::External)
						continue;
					facts.objectPane = true;
					float center[3];
					Place(root, surface.center, center);
					const float distance = light.GetDistance({ center[0], center[1], center[2] });
					if (facts.paneDistance < 0.0f || distance < facts.paneDistance)
						facts.paneDistance = distance;
				}
			} else {
				facts.objectKnown = facts.objectKnown && age >= kGiveUpFrames;
			}
			io_entry.nextLook = a_frame + kRetryFrames;
		}

		const Kind kind = LightKind::Decide(facts);
		io_entry.facts = facts;
		// A status glow stays one when the effect's 3D goes before the light; anything recognised by its pointer replaces it.
		if (!(facts.actor && kind == Kind::Unknown && io_entry.kind == Kind::StatusGlow))
			io_entry.kind = kind;
		if (facts.actor)
			io_entry.settled = kind == Kind::LightSpell || kind == Kind::CastingHand || kind == Kind::HeldLight;
		else if (!LightKind::NeedsSurroundings(facts))
			io_entry.settled = io_entry.kind != Kind::Unknown;
		else
			io_entry.nextLook = a_frame;  // Prepare's
	}

	const KindTable::Entry* KindTable::At(RE::BSLight* a_light, std::uint32_t a_frame)
	{
		RE::NiLight* niLight = nullptr;
		RE::TESObjectREFR* owner = nullptr;
		if (!a_light || !ReadLight(a_light, &niLight, &owner))
			return nullptr;
		auto& entry = entries_[a_light];
		const bool fresh = entry.niLight != niLight || (owner && entry.owner != owner);
		if (fresh) {
			entry = {};
			entry.niLight = niLight;
			entry.owner = owner ? owner : PlayerAbove(niLight);
			entry.firstFrame = entry.nextLook = a_frame;
		}
		entry.lastFrame = a_frame;
		if (fresh || (!entry.settled && a_frame >= entry.nextLook && !LightKind::NeedsSurroundings(entry.facts)))
			Look(a_light, entry, a_frame);
		return &entry;
	}

	const KindTable::Entry* KindTable::Find(const RE::BSLight* a_light, const void* a_niLight, const void* a_owner) const
	{
		const auto it = entries_.find(a_light);
		return it != entries_.end() && it->second.niLight == a_niLight && (!a_owner || it->second.owner == a_owner) ? &it->second : nullptr;
	}

	void KindTable::AddSources(RE::TESObjectREFR* a_ref, const Object& a_object, std::vector<Source>& o_sources) const
	{
		if (a_object.surfaces.empty())
			return;
		RE::NiTransform root;
		bool sky = false;
		if (!ReadPlace(a_ref, &root, &sky))
			return;
		for (const auto& surface : a_object.surfaces) {
			const auto type = surface.emitter == Emitter::Flame ? Source::Type::Flame :
			                  surface.emitter == Emitter::External && sky ? Source::Type::Pane :
			                                                                Source::Type::Glow;
			Source source{ type, {}, surface.radius * root.scale };
			Place(root, surface.center, source.position);
			o_sources.push_back(source);
		}
	}

	bool KindTable::FindCells(std::uint32_t a_frame, double a_until)
	{
		auto* tes = RE::TES::GetSingleton();
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (!tes || !player)
			return false;
		static thread_local std::vector<RE::TESObjectCELL*> attached;
		attached.clear();
		if (tes->interiorCell) {
			attached.push_back(tes->interiorCell);
		} else if (const auto length = tes->gridCells ? tes->gridCells->length : 0u) {
			for (std::uint32_t x = 0; x < length; ++x)
				for (std::uint32_t y = 0; y < length; ++y)
					if (auto* cell = tes->gridCells->GetCell(x, y); cell && cell->IsAttached())
						attached.push_back(cell);
		}
		std::erase_if(cells_, [&](const auto& a_cell) { return std::find(attached.begin(), attached.end(), a_cell.first) == attached.end(); });
		const auto eye = player->GetPosition();
		bool filled = false;
		for (auto* pointer : attached) {
			if (filled && NowMs() > a_until)
				return false;
			auto [it, fresh] = cells_.try_emplace(pointer);
			auto& cell = it->second;
			if (const auto* place = pointer->IsInteriorCell() ? nullptr : pointer->GetCoordinates()) {
				const float dx = place->worldX + 2048.0f - eye.x, dy = place->worldY + 2048.0f - eye.y;
				cell.distance2 = dx * dx + dy * dy;
			}
			// References still join a cell after it is attached.
			const std::size_t count = pointer->GetRuntimeData().references.size();
			if (!fresh && (count == cell.count || a_frame - cell.begun >= kGiveUpFrames))
				continue;
			if (fresh)
				cell.begun = a_frame;
			cell.count = count;
			cell.next = 0;
			cell.looked = false;
			cell.nextRound = a_frame;
			cell.waiting.clear();
			cell.sources.clear();
			pointer->ForEachReference([&](RE::TESObjectREFR* a_ref) {
				cell.waiting.push_back({ a_ref->GetFormID(), a_ref->GetPosition() });
				return RE::BSContainer::ForEachResult::kContinue;
			});
			cell.looked = cell.waiting.empty();
			filled = true;
		}
		return !attached.empty();
	}

	void KindTable::Prepare(const std::vector<RE::BSLight*>& a_lights, std::uint32_t a_frame, double a_ms)
	{
		const double start = NowMs();
		const auto late = [&] { return NowMs() - start > a_ms; };
		const bool allCells = FindCells(a_frame, start + a_ms);

		static thread_local std::vector<Cell*> order;
		order.clear();
		for (auto& [pointer, cell] : cells_)
			if (!cell.waiting.empty() && a_frame >= cell.nextRound)
				order.push_back(&cell);
		std::sort(order.begin(), order.end(), [](const Cell* a, const Cell* b) { return a->distance2 < b->distance2; });
		bool stop = false;
		for (auto* cell : order) {
			const bool last = a_frame - cell->begun >= kGiveUpFrames;
			auto& waiting = cell->waiting;
			// Those kept for another round are gathered at the front.
			while (cell->next < waiting.size() && !(stop = late())) {
				auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(waiting[cell->next].id);
				const Use use = ref ? UseOf(ref) : Use::Never;
				bool keep = use == Use::Wait;
				if (use == Use::Now) {
					const auto* object = ObjectOf(ref, a_frame);
					keep = object && !object->known;
					if (object && (object->known || last))
						AddSources(ref, *object, cell->sources);
				}
				if (keep && !last) {
					++cell->next;
				} else {
					waiting[cell->next] = waiting.back();
					waiting.pop_back();
				}
			}
			if (stop)
				break;
			cell->next = 0;
			cell->looked = true;
			cell->nextRound = a_frame + kRetryFrames;
		}

		// The lights of other objects, and which lights ask.
		static thread_local std::vector<Source> lit;
		static thread_local std::vector<Entry*> asking;
		lit.clear();
		asking.clear();
		for (auto* light : a_lights) {
			auto* entry = const_cast<Entry*>(At(light, a_frame));
			if (!entry || !entry->facts.readable)
				continue;
			if (LightKind::NeedsSurroundings(entry->facts)) {
				if (!entry->settled && a_frame >= entry->nextLook)
					asking.push_back(entry);
			} else if (!entry->facts.actor && !entry->facts.transient && entry->facts.owner && !entry->facts.bodyless && !(entry->facts.objectPane && entry->facts.followsSky)) {
				const auto& p = entry->niLight->world.translate;
				lit.push_back({ Source::Type::Lit, { p.x, p.y, p.z }, 0.0f });
			}
		}
		for (auto* entry : asking) {
			if ((stop = stop || late()))
				break;
			const auto p = entry->owner->GetPosition();
			const float position[3] = { p.x, p.y, p.z };
			LightKind::Surroundings around;
			around.known = allCells;
			for (const auto& [pointer, cell] : cells_) {
				if (const auto* place = pointer->IsInteriorCell() ? nullptr : pointer->GetCoordinates()) {
					constexpr float kMargin = 1024.0f;  // objects reach out of their cell
					if (p.x < place->worldX - kMargin || p.x > place->worldX + 4096.0f + kMargin || p.y < place->worldY - kMargin || p.y > place->worldY + 4096.0f + kMargin)
						continue;
				}
				around.known &= cell.looked && std::none_of(cell.waiting.begin(), cell.waiting.end(),
												   [&](const Cell::Reference& a_ref) { return a_ref.position.GetDistance(p) <= LightKind::kSourceReach + 512.0f; });
				for (const auto& source : cell.sources)
					LightKind::Consider(position, source, around);
			}
			for (const auto& source : lit)
				LightKind::Consider(position, source, around);
			const std::uint32_t age = a_frame - entry->firstFrame;
			around.known |= age >= kGiveUpFrames;
			entry->facts.around = around;
			entry->kind = LightKind::Decide(entry->facts);
			// Objects and their lights still arrive: only an answer nothing can overrule is final at once.
			const bool last = age >= kGiveUpFrames;
			entry->settled = last || entry->kind == Kind::FlameCompanion || (entry->facts.followsSky && entry->kind == Kind::WindowFill);
			entry->nextLook = a_frame + (around.known ? 32u : kRetryFrames);
		}
		lastMs_ = NowMs() - start;
		loadMs_ += lastMs_;
	}

	void KindTable::Leave()
	{
		cells_.clear();
		std::erase_if(objects_, [](const auto& a_object) { return a_object.second.temporary || !a_object.second.known; });
		loadMs_ = 0.0;
	}

	void KindTable::Trim(std::uint32_t a_frame)
	{
		if (a_frame - lastTrim_ < 64u)
			return;
		lastTrim_ = a_frame;
		std::erase_if(entries_, [&](const auto& a_entry) { return a_frame - a_entry.second.lastFrame > 600u; });
	}

	KindTable::Cost KindTable::GetCost() const
	{
		Cost cost;
		cost.lastMs = lastMs_;
		cost.loadMs = loadMs_;
		cost.objects = static_cast<std::uint32_t>(objects_.size());
		for (const auto& [pointer, cell] : cells_) {
			cost.sources += static_cast<std::uint32_t>(cell.sources.size());
			cost.waiting += static_cast<std::uint32_t>(cell.waiting.size());
		}
		return cost;
	}
}
