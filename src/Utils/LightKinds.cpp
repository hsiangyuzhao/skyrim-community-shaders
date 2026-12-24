#include "Utils/LightKinds.h"
#include "Utils/LightSwitch.h"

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

		bool ReadLight(const RE::BSLight* a_light, RE::NiLight** o_niLight, RE::TESObjectREFR** o_owner, const void** o_parent)
		{
			__try {
				auto* light = a_light->light.get();
				*o_niLight = light;
				*o_parent = light ? light->parent : nullptr;
				*o_owner = light ? light->GetUserData() : nullptr;
				return light != nullptr;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}

		/// The engine should clear a light's owner when it frees it. If it ever does not, this reads nothing.
		bool ReadOwner(RE::TESObjectREFR* a_owner, RE::FormID* o_id, float (*o_position)[3])
		{
			__try {
				*o_id = a_owner->GetFormID();
				const auto p = a_owner->GetPosition();
				(*o_position)[0] = p.x;
				(*o_position)[1] = p.y;
				(*o_position)[2] = p.z;
				return true;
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
			bool hiddenToo = false;  ///< what the object can show, not what it shows now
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
			if (io_walk.shared)
				return;  // a system does not use another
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
			if (++io_walk.nodes > kMaxNodes || io_walk.count >= kMaxShapes || (!io_walk.shared && !io_walk.hiddenToo && a_object->GetFlags().any(RE::NiAVObject::Flag::kHidden)))
				return;
			if (auto* geometry = a_object->AsGeometry()) {
				LightKind::SurfaceFacts facts;
				ReadSurface(geometry, facts);
				if (io_walk.hiddenToo)
					facts.emission = 1.0f;  // it may be dark now and glow later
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
		__declspec(noinline) bool WalkReferenceUnsafe(RE::TESObjectREFR* a_ref, Walk& o_walk)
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
			return true;
		}
		bool WalkReference(RE::TESObjectREFR* a_ref, Walk* o_walk, bool a_hiddenToo)
		{
			o_walk->count = o_walk->nodes = 0;
			o_walk->waiting = o_walk->shared = false;
			o_walk->hiddenToo = a_hiddenToo;
			__try {
				return WalkReferenceUnsafe(a_ref, *o_walk);
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}
		thread_local Walk g_walk;

		bool FollowsSky(const RE::TESObjectREFR* a_ref)
		{
			__try {
				return OwnerFollowsSky(a_ref);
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
		struct ReferenceRead
		{
			Use use = Use::Never;
			RE::FormID id = 0, base = 0;
			float position[3]{};
		};
		__declspec(noinline) void ReadReferenceUnsafe(RE::TESObjectREFR* a_ref, const RE::TESObjectCELL* a_interior, ReferenceRead& o)
		{
			o.id = a_ref->GetFormID();
			const auto p = a_ref->GetPosition();
			o.position[0] = p.x;
			o.position[1] = p.y;
			o.position[2] = p.z;
			if (a_ref->IsDisabled() || a_ref->IsDeleted() || a_ref->GetFormType() == RE::FormType::ActorCharacter)
				return;
			// Indoors the walk over the loaded cells still visits the persistent references of the world outside.
			if (a_interior && a_ref->GetParentCell() != a_interior)
				return;
			auto* base = a_ref->GetBaseObject();
			auto* model = base ? base->As<RE::TESModel>() : nullptr;
			const char* path = model ? model->GetModel() : nullptr;
			if (!path || !*path)
				return;
			o.base = base->GetFormID();
			o.use = a_ref->Get3D() ? Use::Now : Use::Wait;
		}
		ReferenceRead ReadReference(RE::TESObjectREFR* a_ref, const RE::TESObjectCELL* a_interior)
		{
			ReferenceRead read;
			__try {
				ReadReferenceUnsafe(a_ref, a_interior, read);
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				read.use = Use::Never;
			}
			return read;
		}
	}

	const KindTable::Object& KindTable::ObjectOf(RE::TESObjectREFR* a_ref, RE::FormID a_base, double a_now)
	{
		auto [it, fresh] = objects_.try_emplace(a_base);
		auto& object = it->second;
		if (fresh) {
			object.since = object.nextLook = a_now;
			object.temporary = LightKind::MadeByTheGame(a_base);
		}
		if (object.known || (!fresh && a_now < object.nextLook))
			return object;
		object.nextLook = a_now + kRetrySeconds;
		if (WalkReference(a_ref, &g_walk, true)) {
			object.shines = g_walk.count > 0;
			object.known = object.shines || !g_walk.waiting || a_now - object.since >= kGiveUpSeconds;
		}
		return object;
	}

	void KindTable::Look(RE::BSLight* a_light, Entry& io_entry, double a_now)
	{
		Facts facts;
		const auto around = io_entry.facts.around;
		const double age = a_now - io_entry.since;
		if (!ReadFacts(a_light, io_entry.owner, &facts)) {
			io_entry.nextLook = a_now + kRetrySeconds;
			return;
		}
		facts.around = around;
		if (facts.actor) {
			HitArt hits;
			auto* actor = static_cast<RE::Actor*>(io_entry.owner);
			ReadHitArt(actor, hits);
			if (!ReadActor(a_light, actor, &hits, &facts.onActor))
				facts.readable = false;
			io_entry.nextLook = age < kActorLookSeconds ? a_now : a_now + kActorRelookSeconds;
		} else if (facts.owner && !facts.transient && !facts.bodyless) {
			const bool walked = WalkReference(io_entry.owner, &g_walk, false);
			facts.objectKnown = (walked && !g_walk.waiting) || age >= kGiveUpSeconds;
			const auto& light = io_entry.niLight->world.translate;
			for (int i = 0; walked && i < g_walk.count; ++i) {
				const auto& shape = g_walk.shapes[i];
				facts.objectFlame |= shape.emitter == Emitter::Flame;
				if (shape.emitter != Emitter::External)
					continue;
				facts.objectPane = true;
				const float distance = light.GetDistance({ shape.center[0], shape.center[1], shape.center[2] });
				if (facts.paneDistance < 0.0f || distance < facts.paneDistance)
					facts.paneDistance = distance;
			}
			io_entry.nextLook = a_now + kRetrySeconds;
		}

		const Kind kind = LightKind::Decide(facts);
		io_entry.facts = facts;
		if (LightKind::NeedsSurroundings(facts))
			return;  // Prepare's: what was found out about it stays until there is a better answer
		if (facts.actor) {
			// Looked at again and again.
			if (LightKind::Overrules(kind, io_entry.kind))
				io_entry.kind = kind;
			return;
		}
		io_entry.kind = kind;
		io_entry.settled = kind != Kind::Unknown;
	}

	const KindTable::Entry* KindTable::At(RE::BSLight* a_light, const Now& a_now)
	{
		RE::NiLight* niLight = nullptr;
		RE::TESObjectREFR* owner = nullptr;
		const void* parent = nullptr;
		if (!a_light || !ReadLight(a_light, &niLight, &owner, &parent))
			return nullptr;
		if (!owner)
			owner = PlayerAbove(niLight);
		auto& entry = entries_[a_light];
		// Its owner may be unloaded and leave the light behind: then it is a light without one, and nothing remembers the address.
		const LightKind::Sighting sighting{ niLight, owner, parent, a_now.frame };
		const bool fresh = LightKind::Anew(entry.seen, sighting, LightKind::NeedsSurroundings(entry.facts));
		if (fresh) {
			entry = {};
			entry.niLight = niLight;
			entry.owner = owner;
			entry.since = entry.nextLook = a_now.seconds;
			entry.serial = ++serial_;
		}
		entry.seen = sighting;
		if (fresh || (!entry.settled && a_now.seconds >= entry.nextLook && !LightKind::NeedsSurroundings(entry.facts)))
			Look(a_light, entry, a_now.seconds);
		return &entry;
	}

	const KindTable::Entry* KindTable::Find(const RE::BSLight* a_light, const void* a_niLight) const
	{
		const auto it = entries_.find(a_light);
		return it != entries_.end() && it->second.niLight == a_niLight ? &it->second : nullptr;
	}

	void KindTable::NoteReference(RE::TESObjectREFR* a_ref, const RE::TESObjectCELL* a_interior, const RE::NiPoint3& a_player, double a_now)
	{
		using State = LightKind::SourceTable::State;
		const auto read = ReadReference(a_ref, a_interior);
		if (read.use == Use::Never)
			return sources_.Note(read.id, State::Nothing, read.position);
		if (read.use == Use::Wait) {
			// The persistent references of a whole world are visited: far ones have no 3D and will not get it now.
			constexpr float kLoadedReach = 6.0f * 4096.0f;
			const float dx = read.position[0] - a_player.x, dy = read.position[1] - a_player.y;
			return sources_.Note(read.id, a_interior || dx * dx + dy * dy <= kLoadedReach * kLoadedReach ? State::Waiting : State::Nothing, read.position);
		}
		const auto& object = ObjectOf(a_ref, read.base, a_now);
		if (!object.known)
			return sources_.Note(read.id, State::Waiting, read.position);
		if (!object.shines)
			return sources_.Note(read.id, State::Here, read.position);
		if (!WalkReference(a_ref, &g_walk, false))
			return sources_.Note(read.id, State::Waiting, read.position);
		static thread_local std::vector<Source> found;
		found.clear();
		const bool sky = FollowsSky(a_ref);
		for (int i = 0; i < g_walk.count; ++i) {
			const auto& shape = g_walk.shapes[i];
			const auto type = shape.emitter == Emitter::Flame ? Source::Type::Flame :
			                  shape.emitter == Emitter::External && sky ? Source::Type::Pane :
			                                                              Source::Type::Glow;
			found.push_back({ type, { shape.center[0], shape.center[1], shape.center[2] }, shape.radius });
		}
		sources_.Note(read.id, State::Here, read.position, found);
	}

	void KindTable::Sweep(double a_now, double a_until, bool a_all)
	{
		auto* tes = RE::TES::GetSingleton();
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (!tes || !player)
			return;
		const auto* interior = tes->interiorCell;
		const auto eye = player->GetPosition();
		// The engine's own list of everything loaded: the cells of the grid or the interior, and the cell that holds a world's persistent
		// references. References are held only while this function runs.
		static thread_local std::vector<RE::NiPointer<RE::TESObjectREFR>> slice;
		const std::size_t most = a_all ? SIZE_MAX : 1024;
		bool more = true;
		while (more && NowMs() < a_until) {
			more = false;
			slice.clear();
			std::size_t index = 0;
			tes->ForEachReference([&](RE::TESObjectREFR* a_ref) {
				if (index++ < cursor_)
					return RE::BSContainer::ForEachResult::kContinue;
				if (slice.size() >= most) {
					more = true;
					return RE::BSContainer::ForEachResult::kStop;
				}
				slice.emplace_back(a_ref);
				return RE::BSContainer::ForEachResult::kContinue;
			});
			for (const auto& ref : slice) {
				if ((cursor_ & 15u) == 0 && NowMs() >= a_until) {
					more = true;
					break;
				}
				NoteReference(ref.get(), interior, eye, a_now);
				++cursor_;
			}
		}
		slice.clear();
		if (!more) {
			sources_.EndRound();
			lastRoundFrames_ = roundFrames_;
			lastRoundReferences_ = static_cast<std::uint32_t>(cursor_);
			nextRound_ = a_now + kRoundSeconds;
			roundEndedMs_ = NowMs();
		}
	}

	void KindTable::Prepare(const std::vector<RE::BSLight*>& a_lights, const Now& a_now, double a_ms, Pace a_pace)
	{
		if (prepared_ == a_now.frame && a_pace == Pace::Playing)
			return;
		prepared_ = a_now.frame;
		const double start = NowMs();
		const double until = start + a_ms;

		static thread_local std::vector<Entry*> alone;
		alone.clear();
		bool unanswered = false;
		double newest = 0.0;
		for (auto* light : a_lights) {
			auto* entry = const_cast<Entry*>(At(light, a_now));
			if (!entry || !entry->facts.readable || !entry->owner)
				continue;
			const auto& facts = entry->facts;
			if (LightKind::NeedsSurroundings(facts)) {
				alone.push_back(entry);
				if (entry->kind == Kind::Unknown) {
					unanswered = true;
					newest = std::max(newest, entry->since);
				}
			} else if (!facts.actor && !facts.transient && !facts.bodyless && !(facts.objectPane && facts.followsSky)) {
				const auto& p = entry->niLight->world.translate;
				RE::FormID id = 0;
				float unused[3];
				if (ReadOwner(entry->owner, &id, &unused))
					sources_.NoteLit(id, entry->niLight, { p.x, p.y, p.z });
			}
		}
		// What is known already answers most of them, before the time goes into looking around.
		if (a_pace == Pace::Playing)
			Answer(alone, a_now.seconds, start + a_ms * 0.5);
		// A light that came while a round was under way needs the next one: at once. Otherwise not without a pause.
		const bool asked = sources_.Rounds() == 0 || (unanswered && (newest > sources_.RoundBegan() || start - roundEndedMs_ >= kAskedRoundMs));
		if (a_pace == Pace::Arrived || (!sources_.InRound() && (asked || a_now.seconds >= nextRound_))) {
			sources_.BeginRound(a_now.seconds);
			cursor_ = 0;
			roundFrames_ = 0;
		}
		if (sources_.InRound()) {
			++roundFrames_;
			Sweep(a_now.seconds, until, a_pace != Pace::Playing);
		}
		Answer(alone, a_now.seconds, until);
		lastMs_ = NowMs() - start;
		loadMs_ += lastMs_;
	}

	void KindTable::Answer(const std::vector<Entry*>& a_alone, double a_now, double a_until)
	{
		for (auto* entry : a_alone) {
			if (entry->kind != Kind::Unknown && entry->asked == sources_.Revision())
				continue;
			if (NowMs() >= a_until)
				break;
			RE::FormID id = 0;
			float position[3];
			if (!ReadOwner(entry->owner, &id, &position))
				continue;
			const auto around = sources_.Around(position, entry->since, a_now);
			// An answer once given stays until there is a complete one that differs: a light that is off does not come on in between.
			if (!around.known)
				continue;
			entry->facts.around = around;
			entry->kind = LightKind::Decide(entry->facts);
			entry->asked = sources_.Revision();
		}
	}

	void KindTable::Leave()
	{
		sources_.Clear();
		cursor_ = 0;
		nextRound_ = 0.0;
		std::erase_if(objects_, [](const auto& a_object) { return a_object.second.temporary || !a_object.second.known; });
		loadMs_ = 0.0;
	}

	void KindTable::Trim(std::uint32_t a_frame)
	{
		if (a_frame - lastTrim_ < 64u)
			return;
		lastTrim_ = a_frame;
		std::erase_if(entries_, [&](const auto& a_entry) { return a_frame - a_entry.second.seen.frame > 600u; });
	}

	KindTable::Cost KindTable::GetCost() const
	{
		Cost cost;
		cost.lastMs = lastMs_;
		cost.loadMs = loadMs_;
		cost.objects = static_cast<std::uint32_t>(objects_.size());
		cost.table = sources_.GetSize();
		cost.complete = sources_.Rounds() != 0;
		cost.roundFrames = lastRoundFrames_;
		cost.roundReferences = lastRoundReferences_;
		return cost;
	}
}
