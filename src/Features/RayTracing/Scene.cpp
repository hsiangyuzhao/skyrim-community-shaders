#include "Scene.h"
#include "Features/Upscaling/WorldCamera.h"  // (54o) the one world-camera read
#include "SceneCoreEngine.h"  // (S1.1a)
#include "ArrivalGate.h"  // (54k) when a cell may be captured behind a loading screen

#include "CasterFilter.h"
#include "Wind.h"
#include "RtLaps.h"  // (S1.4a C3) gather sub-laps
#include "SceneSnapshot.h"  // (54b) SnapshotMaterial / SnapshotTerrainMaterial
#include "SceneWalk.h"
#include "Utils/FrameTrace.h"
#include "TruePBR/BSLightingShaderMaterialPBRLandscape.h"  // (53o) Shading Matches Screen: True PBR landscape tiles

#include <DirectXPackedVector.h>
#include <bit>

namespace RayTracingScene
{
	namespace
	{
		using RayTracingSceneCore::kChunkTriangles;  // (S1.1a) SceneCore.h
		constexpr std::size_t kValidatePerFrame = 384;
		constexpr std::uint32_t kSettleFrames = 30;     // a new cell waits this long before its capture starts

		std::int64_t Qpc()
		{
			LARGE_INTEGER t;
			QueryPerformanceCounter(&t);
			return t.QuadPart;
		}

		double QpcMs()
		{
			static const double toMs = [] {
				LARGE_INTEGER f;
				QueryPerformanceFrequency(&f);
				return f.QuadPart > 0 ? 1000.0 / static_cast<double>(f.QuadPart) : 0.0;
			}();
			return toMs;
		}

		using RayTracingSceneTable::Follow;
		/// Plants out of sight are posed for the sun's, the lamps' and the short rays; what a reflection shows of them may sway as it last did (their number
		/// makes every plant of the area too dear each frame).
		constexpr std::uint32_t kPlantMask = RayTracingSceneTable::MaskOf(RayTracingSceneTable::Class::PlantCutout);
		static_assert(static_cast<int>(RE::FormType::Scroll) == 0x17 && static_cast<int>(RE::FormType::Activator) == 0x18 && static_cast<int>(RE::FormType::Container) == 0x1C &&
					  static_cast<int>(RE::FormType::Light) == 0x1F && static_cast<int>(RE::FormType::Static) == 0x22 && static_cast<int>(RE::FormType::MovableStatic) == 0x24 &&
					  static_cast<int>(RE::FormType::Tree) == 0x26 && static_cast<int>(RE::FormType::Furniture) == 0x28 && static_cast<int>(RE::FormType::NPC) == 0x2B &&
					  static_cast<int>(RE::FormType::AlchemyItem) == 0x2E && static_cast<int>(RE::FormType::Note) == 0x30 && static_cast<int>(RE::FormType::SoulGem) == 0x34);

		/// How a reference's shapes follow it (RayTracingSceneTable::FollowOf).
		Follow FollowOf(RE::TESObjectREFR* a_ref)
		{
			if (a_ref->GetFormType() == RE::FormType::ActorCharacter)
				return Follow::Actor;
			auto* base = a_ref->GetBaseObject();
			return base ? RayTracingSceneTable::FollowOf(static_cast<std::uint8_t>(base->GetFormType())) : Follow::Movable;
		}
		bool OwnInstances(Follow a_follow) { return a_follow == Follow::Movable || a_follow == Follow::Item || a_follow == Follow::Plant; }

		bool LandscapeCaptured() { return kCaptureLandscape; }

		ObjectKind ToObjectKind(Follow a_follow)
		{
			return a_follow == Follow::Item ? ObjectKind::Item : (a_follow == Follow::Plant ? ObjectKind::Tree : ObjectKind::Movable);
		}

		/// Copies engine-owned mesh memory; false instead of a crash if a mod left a bad pointer.
		bool SafeCopy(void* a_destination, const void* a_source, std::size_t a_bytes)
		{
			__try {
				std::memcpy(a_destination, a_source, a_bytes);
				return true;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}

		/// (45g) This node's own userData (CommonLib's GetUserData() falls back to the parents).
		RE::TESObjectREFR* NodeOwner(RE::NiAVObject* a_node)
		{
			return REL::RelocateMember<RE::TESObjectREFR*>(a_node, 0x0F8, 0x110);
		}

		/// (S1.1b) The owning reference of a shape as the legacy vegetation rule reads it (IsVegetation, 45j): the first node up the chain with an
		/// owner; its base object's form type and model path (RayTracingShapeClass::LegacyVegetation; the plant words moved there).
		void ReadOwnerFacts(RE::BSGeometry* a_geometry, RayTracingShapeClass::WorldFacts& io_facts, RE::TESObjectREFR** o_owner)
		{
			int depth = 0;
			for (RE::NiAVObject* node = a_geometry; node && depth < 64; node = node->parent, ++depth) {
				if (auto* owner = NodeOwner(node)) {
					if (o_owner)
						*o_owner = owner;
					if (auto* base = owner->GetBaseObject()) {
						io_facts.ownerFound = true;
						io_facts.ownerBaseType = static_cast<std::uint8_t>(base->GetFormType());
						auto* model = base->As<RE::TESModel>();
						const char* path = model ? model->GetModel() : nullptr;
						io_facts.ownerModel = path ? path : "";
					}
					break;
				}
			}
		}

		/// The diffuse texture path of a Lighting-shader shape (SEH: a mod can leave it dangling).
		bool ReadDiffusePath(RE::BSLightingShaderProperty* a_lighting, char (&o_path)[512])
		{
			o_path[0] = 0;
			__try {
				auto* material = static_cast<RE::BSLightingShaderMaterialBase*>(a_lighting->material);
				if (!material)
					return false;
				RE::NiSourceTexture* source = material->diffuseTexture.get();
				const char* name = source ? source->name.c_str() : nullptr;
				if (!name)
					return false;
				strncpy_s(o_path, name, _TRUNCATE);
				return true;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				o_path[0] = 0;
				return false;
			}
		}

		/// (S1.1b) The NIF material alpha (1 when unreadable). SEH-guarded.
		float ReadMaterialAlphaValue(RE::BSLightingShaderProperty* a_lighting)
		{
			__try {
				auto* material = static_cast<RE::BSLightingShaderMaterialBase*>(a_lighting->material);
				return material ? material->materialAlpha : 1.0f;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return 1.0f;
			}
		}

		/// (47g) NIF material alpha <= 1/255 (not the fade alpha): an invisible helper mesh. SEH-guarded.
		bool MaterialAlphaZero(RE::BSLightingShaderProperty* a_lighting)
		{
			__try {
				auto* material = static_cast<RE::BSLightingShaderMaterialBase*>(a_lighting->material);
				return material && material->materialAlpha <= 1.0f / 255.0f;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}
	}

	bool Scene::IsWindowMask(RE::BSGeometry* a_geometry)
	{
		if (!a_geometry)
			return false;
		const auto& runtime = a_geometry->GetGeometryRuntimeData();
		auto* lighting = netimmerse_cast<RE::BSLightingShaderProperty*>(runtime.properties[RE::BSGeometry::States::kEffect].get());
		// (S1.1b) The path rule is RayTracingShapeClass::LegacyWindowMaskPath (moved unchanged).
		RayTracingShapeClass::WorldFacts facts;
		facts.lighting = lighting != nullptr;
		char path[512];
		facts.diffusePathRead = lighting && ReadDiffusePath(lighting, path);
		if (facts.diffusePathRead)
			facts.diffusePath = path;
		return RayTracingShapeClass::LegacyWindowMaskPath(facts);
	}

	bool Scene::IsTwoSided(const RE::BSGeometry* a_geometry)
	{
		if (!a_geometry)
			return true;
		const auto& runtime = const_cast<RE::BSGeometry*>(a_geometry)->GetGeometryRuntimeData();
		auto* lighting = netimmerse_cast<RE::BSLightingShaderProperty*>(runtime.properties[RE::BSGeometry::States::kEffect].get());
		return !lighting || lighting->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kTwoSided);
	}

	bool Scene::IsVegetation(RE::BSGeometry* a_geometry)
	{
		if (!a_geometry)
			return false;
		const auto& runtime = a_geometry->GetGeometryRuntimeData();
		auto* lighting = netimmerse_cast<RE::BSLightingShaderProperty*>(runtime.properties[RE::BSGeometry::States::kEffect].get());
		// (S1.1b) The rule is RayTracingShapeClass::LegacyVegetation (moved unchanged): an OR of four independent tests (tree-anim flag, the owner,
		// the shape name, the diffuse path). The facts are read in that order and the rule is asked after each read, so the reads stop where the
		// old code returned (facts not read yet stay at values that fail their test).
		RayTracingShapeClass::WorldFacts facts;
		facts.lighting = lighting != nullptr;
		facts.shaderFlags = lighting ? static_cast<std::uint64_t>(lighting->flags.underlying()) : 0;
		if (RayTracingShapeClass::LegacyVegetation(facts))
			return true;
		ReadOwnerFacts(a_geometry, facts, nullptr);
		if (RayTracingShapeClass::LegacyVegetation(facts))
			return true;
		const char* name = a_geometry->name.c_str();
		facts.name = name ? name : "";
		if (RayTracingShapeClass::LegacyVegetation(facts))
			return true;
		char path[512];
		facts.diffusePathRead = lighting && ReadDiffusePath(lighting, path);
		if (facts.diffusePathRead)
			facts.diffusePath = path;
		return RayTracingShapeClass::LegacyVegetation(facts);
	}

	RayTracingShapeClass::WorldFacts Scene::ReadWorldFacts(RE::BSGeometry* a_geometry, bool a_land, RE::TESObjectREFR** o_owner)
	{
		// (S1.1b) Every fact the legacy and data-driven world rules read (the record build at capture).
		RayTracingShapeClass::WorldFacts facts;
		const auto& runtime = a_geometry->GetGeometryRuntimeData();
		auto* lighting = netimmerse_cast<RE::BSLightingShaderProperty*>(runtime.properties[RE::BSGeometry::States::kEffect].get());
		facts.lighting = lighting != nullptr;
		facts.shaderFlags = lighting ? static_cast<std::uint64_t>(lighting->flags.underlying()) : 0;
		facts.materialAlpha = lighting ? ReadMaterialAlphaValue(lighting) : 1.0f;
		ReadOwnerFacts(a_geometry, facts, o_owner);
		const char* name = a_geometry->name.c_str();
		facts.name = name ? name : "";
		char path[512];
		facts.diffusePathRead = lighting && ReadDiffusePath(lighting, path);
		if (facts.diffusePathRead)
			facts.diffusePath = path;
		if (auto* alpha = netimmerse_cast<RE::NiAlphaProperty*>(runtime.properties[RE::BSGeometry::States::kProperty].get())) {
			facts.alphaTest = alpha->GetAlphaTesting();
			facts.alphaBlend = alpha->GetAlphaBlending();
			facts.alphaThreshold = alpha->alphaThreshold;
		}
		facts.land = a_land;
		return facts;
	}

	RayTracingShapeClass::ShapeRecord Scene::NewRecord(RayTracingShapeClass::Kind a_kind, RayTracingRT::InstanceCategory a_category, bool a_acceptFoliage,
		const RE::TESObjectREFR* a_ownerRef, const RE::NiAVObject* a_ownerRoot)
	{
		// (S1.1b) The record of a captured shape (spec-s11 section 2.2). (S1.1 review SF1) Only identity, kind, category and (cut-outs) the accept
		// decision's foliage value in the capture loop. No engine read: the facts and both columns are read when the record is completed, on
		// demand and outside the capture loops (CompleteRecords). Nothing traced reads a world record in S1.1. (S1.2 review S3) Built before the
		// shape's material is decided: the one material policy reads its kind. (S6) The owner seen now, for the staleness test at completion.
		RayTracingShapeClass::ShapeRecord r;
		r.kind = a_kind;
		r.legacyCategory = static_cast<std::uint8_t>(a_category);
		r.acceptFoliage = a_acceptFoliage;
		r.ownerRef = reinterpret_cast<std::uintptr_t>(a_ownerRef);
		r.ownerRoot = reinterpret_cast<std::uintptr_t>(a_ownerRoot);
		r.pending = true;
		return r;
	}

	void Scene::AddRecord(RE::BSGeometry* a_geometry, RayTracingShapeClass::ShapeRecord&& a_record)
	{
		const std::int64_t start = Qpc();
		auto& entry = records_[a_geometry];
		++entry.second;
		auto& r = entry.first;
		r = std::move(a_record);
		r.recordId = ++recordSerial_;
		r.geometryId = reinterpret_cast<std::uintptr_t>(a_geometry);
		recordClock_.Add(static_cast<double>(Qpc() - start) * QpcMs());
	}

	void Scene::CompleteRecord(const RE::BSGeometry* a_geometry, RayTracingShapeClass::ShapeRecord& r)
	{
		// (S1.1b) Every fact the legacy and data-driven world rules read, then both columns. The legacy column restates the capture's decisions
		// (the vegetation and window-mask rules are not asked of land quadrants); the self-check compares a cut-out's legacyVegetation with the
		// foliage value its accept decision computed (acceptFoliage, which the caster filter consumes: review SF2).
		// (S1.2 review S6) The owner's 3D changed since the capture (the test the resumable cell capture and TakeArrivals use: Get3D() against
		// the root seen): the shape's parents and owner no longer describe what was captured. Stale: not read, left out of the counts.
		if (r.ownerRef && reinterpret_cast<std::uintptr_t>(reinterpret_cast<RE::TESObjectREFR*>(r.ownerRef)->Get3D()) != r.ownerRoot) {
			r.stale = true;
			return;
		}
		auto* geometry = const_cast<RE::BSGeometry*>(a_geometry);
		const bool land = r.kind == RayTracingShapeClass::Kind::Terrain;
		const bool cutout = r.kind == RayTracingShapeClass::Kind::AlphaObject;
		RE::TESObjectREFR* owner = nullptr;
		const auto facts = ReadWorldFacts(geometry, land, &owner);
		if (owner) {
			r.refFormID = owner->GetFormID();
			if (auto* base = owner->GetBaseObject())
				r.baseFormID = base->GetFormID();
		}
		RayTracingShapeClass::FillWorldFacts(facts, r);
		r.twoSided = IsTwoSided(geometry);
		r.legacyVegetation = !land && RayTracingShapeClass::LegacyVegetation(facts);
		r.legacyWindowMask = !land && RayTracingShapeClass::LegacyWindowMaskPath(facts);
		r.legacyEdgeOnlyOpaque = !cutout && facts.alphaTest;  // an alpha-tested shape captured opaque: the 45g edge-only rule
		r.legacyBlendTraced = cutout && !facts.alphaTest && facts.alphaBlend;  // (47h)
		RayTracingShapeClass::ClassifyWorld(facts, cutout, r);
	}

	bool Scene::CompleteRecordGuarded(Scene& a_self, const RE::BSGeometry* a_geometry, RayTracingShapeClass::ShapeRecord& a_record)
	{
		// SEH: the reads walk the shape's parents to its owner and read its material (a mod can leave them dangling).
		__try {
			a_self.CompleteRecord(a_geometry, a_record);
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			return false;
		}
	}

	void Scene::CompleteRecords()
	{
		// (S1.1 review SF1) On demand (Diagnostics > Shape Records, the report, a snapshot): the records registered since the last call. The
		// geometry is alive while its record is (Bury / ReleaseShape drop the record before the geometry goes to the grave list).
		const std::int64_t start = Qpc();
		std::uint32_t done = 0;
		for (auto& [geometry, entry] : records_) {
			auto& r = entry.first;
			if (!r.pending)
				continue;
			if (!CompleteRecordGuarded(*this, geometry, r))
				r.dataClass = RayTracingShapeClass::DataClass::Undetermined;  // unreadable: stays undetermined
			r.pending = false;
			++done;
		}
		if (done > 0)
			recordClock_.AddComplete(static_cast<double>(Qpc() - start) * QpcMs());
	}

	void Scene::DropRecord(const RE::BSGeometry* a_geometry)
	{
		const auto it = records_.find(a_geometry);
		if (it != records_.end() && --it->second.second == 0)
			records_.erase(it);
	}

	const RayTracingShapeClass::ShapeRecord* Scene::FindRecord(const RE::BSGeometry* a_geometry) const
	{
		const auto it = records_.find(a_geometry);
		return it != records_.end() ? &it->second.first : nullptr;
	}

	Scene::RecordCounts Scene::RecordSummary() const
	{
		RecordCounts counts;
		counts.clock = recordClock_;
		// (S1.1 review SF7) Shapes the legacy world rules left out (no record): alpha-tested shapes
		// not traced (vegetation with Foliage on the shadow map, cut-outs off, unusable cut-outs not taken as opaque).
		counts.dropped = stats_.skipped.alphaTested;
		for (const auto& [geometry, entry] : records_) {
			++counts.records;
			if (entry.first.stale) {  // (S1.2 review S6) its owner's 3D changed after the capture: not compared
				++counts.stale;
				continue;
			}
			// (S1.1 review SF2) The self-check: a completed cut-out's legacy vegetation value against its accept decision's (0 expected). (S1.2
			// review S3: the material path check was removed; it compared the kind with itself.)
			if (!entry.first.pending && entry.first.kind == RayTracingShapeClass::Kind::AlphaObject)
				counts.selfCheck += entry.first.legacyVegetation != entry.first.acceptFoliage ? 1u : 0u;
			counts.disagreements += RayTracingShapeClass::Disagreements(entry.first).empty() ? 0u : 1u;
			counts.undetermined += entry.first.dataClass == RayTracingShapeClass::DataClass::Undetermined ? 1u : 0u;
		}
		return counts;
	}

	void Scene::LogShapeClassReport() const
	{
		std::uint32_t lines = 0, total = 0;
		for (const auto& [geometry, entry] : records_) {
			const auto& r = entry.first;
			const auto differs = RayTracingShapeClass::Disagreements(r);
			if (differs.empty())
				continue;
			++total;
			if (lines >= 2000)
				continue;
			std::string what;
			for (const char* d : differs)
				what += std::string(what.empty() ? "" : ", ") + d;
			logger::info("[RayTracing] Shape class: ref {:08X} base {:08X} (type {}) '{}' {} legacy {} | data {} ({}, {}) | differs: {} | inputs: shader flags {:016X}, "
						 "alpha test {} blend {}, material alpha {:.3f}",
				r.refFormID, r.baseFormID, r.baseFormType, r.name, RayTracingShapeClass::KindName(r.kind), RayTracingShapeClass::LegacySummary(r),
				RayTracingShapeClass::DataClassName(r.dataClass), RayTracingShapeClass::RuleName(r.dataRule), RayTracingShapeClass::ConfidenceName(r.confidence), what,
				r.shaderFlags, r.alphaTest, r.alphaBlend, r.materialAlpha);
			++lines;
		}
		logger::info("[RayTracing] Shape class report (world): {} shape(s) whose data class differs from the legacy decision ({} logged)", total, lines);
		// (S1.1 review SF7) Records without a data class, by the missing input (never counted as a difference), and the shapes left out before a
		// record by the legacy rules, by reason.
		std::map<std::string, std::uint32_t> undetermined;
		for (const auto& [geometry, entry] : records_)
			if (entry.first.dataClass == RayTracingShapeClass::DataClass::Undetermined)
				++undetermined[RayTracingShapeClass::RuleName(entry.first.dataRule)];
		for (const auto& [rule, count] : undetermined)
			logger::info("[RayTracing] Shape records (world): undetermined by missing input {}: {}", rule, count);
		logger::info("[RayTracing] Shape records (world): left out before a record by the legacy rules: alpha-tested not traced {} "
			"(of which unusable cut-outs {})", stats_.skipped.alphaTested, stats_.skipped.alphaUnusable);
	}

	const void* Scene::LandSignature(RE::TESObjectCELL* a_cell)
	{
		auto* land = a_cell->GetRuntimeData().cellLand;
		if (!land || !land->loadedData)
			return nullptr;
		// The quadrant meshes change identity whenever the land 3D is rebuilt.
		return land->loadedData->geom[0].get();
	}

	void Scene::IndexGeometry(const RE::BSGeometry* a_geometry, bool a_add)
	{
		if (!a_geometry)
			return;
		if (a_add) {
			++capturedGeometries_[a_geometry];
			return;
		}
		const auto it = capturedGeometries_.find(a_geometry);
		if (it != capturedGeometries_.end() && --it->second == 0)
			capturedGeometries_.erase(it);
	}

	void Scene::Bury(Cell& a_cell)
	{
		// (45j) The engine objects this capture held: dropped a bounded number per frame.
		for (auto& geometry : a_cell.geometries) {
			IndexGeometry(geometry.get(), false);
			DropRecord(geometry.get());  // (S1.1b)
			if (geometry)
				geometryGrave_.push_back(std::move(geometry));
		}
		for (auto& tracked : a_cell.tracked) {
			const auto it = a_cell.live ? trackedRefs_.find(tracked.ref.get()) : trackedRefs_.end();
			if (it != trackedRefs_.end() && --it->second.count == 0)
				trackedRefs_.erase(it);
			if (tracked.ref)
				refGrave_.push_back(std::move(tracked.ref));
		}
		for (auto& ref : a_cell.pending)
			if (ref)
				refGrave_.push_back(std::move(ref));
	}

	void Scene::DrainGraves(double a_budgetMs)
	{
		// At least a few hundred per frame (most drops are plain reference count decrements), more
		// while the budget lasts. Leftovers wait for the next frame.
		const std::int64_t start = Qpc();
		const std::int64_t deadline = start + static_cast<std::int64_t>(a_budgetMs / std::max(QpcMs(), 1e-9));
		std::size_t dropped = 0;
		while ((!geometryGrave_.empty() || !refGrave_.empty()) && (dropped < 256 || Qpc() < deadline)) {
			for (int i = 0; i < 64 && !geometryGrave_.empty(); ++i, ++dropped)
				geometryGrave_.pop_back();
			for (int i = 0; i < 64 && !refGrave_.empty(); ++i, ++dropped)
				refGrave_.pop_back();
		}
		times_.release = static_cast<float>(static_cast<double>(Qpc() - start) * QpcMs());
		times_.releasePending = static_cast<std::uint32_t>(geometryGrave_.size() + refGrave_.size());
	}

	void Scene::ReleaseTerrain(RayTracingRT::Backend& a_backend, Cell& a_cell)
	{
		// (48a)
		if (a_cell.terrainBlas != RayTracingRT::kInvalidBlas)
			a_backend.ReleaseBlas(a_cell.terrainBlas);
		a_cell.terrainBlas = RayTracingRT::kInvalidBlas;
		a_cell.terrainSignature = nullptr;
		a_cell.terrainTriangles = 0;
		a_cell.terrainTried = false;
		Forget(a_cell.terrainLeft);
		for (auto& material : a_cell.terrainMaterials) {  // (48f)
			if (material != RayTracingRT::kNoMaterial)
				a_backend.ReleaseMaterial(material);
			material = RayTracingRT::kNoMaterial;
		}
	}

	bool Scene::ReadTerrainQuad(Cell& a_cell, int a_quad, RE::BSTriShape* a_shape, const RE::TESObjectLAND::LoadedLandData& a_land, RayTracingRT::ChunkGeometry& o_chunk,
		std::uint16_t a_material)
	{
		// (48a) One landscape quadrant (17 x 17 vertices, 16 x 16 quads) into the cell's terrain chunk, positions relative to the cell's origin (as its
		// static chunks): SceneCore::TerrainQuad, from the engine's CPU vertex copy, without one from LoadedLandData::heights.
		static thread_local RawMesh mesh;
		bool read = false;
		if (a_shape) {
			const SkipCounts savedSkips = stats_.skipped;  // this is not a capture of a caster: its skips do not count there
			read = ReadMesh(a_shape, true, mesh) && mesh.vertexCount == 289;
			stats_.skipped = savedSkips;
		}
		const RayTracingSceneCore::LandQuad land{ a_land.heights, a_land.percents[a_quad], { a_land.heightExtents.x, a_land.heightExtents.y } };
		const auto source = RayTracingSceneCore::TerrainQuad(a_quad, read, mesh, land, a_shape ? RayTracingSceneCore::ToSphere(a_shape->worldBound) : RayTracingSceneCore::Sphere{},
			static_cast<double>(a_cell.x) * kCellUnits, static_cast<double>(a_cell.y) * kCellUnits, config_.materials, a_material, o_chunk);
		const char* reason = nullptr;
		switch (source) {
		case RayTracingSceneCore::TerrainQuadSource::Cpu:
			++stats_.terrainQuadsCpu;
			return true;
		case RayTracingSceneCore::TerrainQuadSource::Heights:
			++stats_.terrainQuadsHeights;
			return true;
		case RayTracingSceneCore::TerrainQuadSource::FailedExtents:
			reason = "the cell's height extents do not describe its heights";
			break;
		case RayTracingSceneCore::TerrainQuadSource::FailedVertices:
			reason = "its vertex copy differs from the cell's heights";
			break;
		case RayTracingSceneCore::TerrainQuadSource::FailedBound:
			reason = "it lies outside its shape's world bound";
			break;
		}
		if (++stats_.terrainQuadsFailed <= 24)
			logger::warn("[RayTracing] Terrain for reflections: cell ({}, {}) quadrant {} left out: {}", a_cell.x, a_cell.y, a_quad, reason);
		return false;
	}

	void Scene::UpdateTerrain(RayTracingRT::Backend& a_backend, std::int64_t a_deadline)
	{
		// (48a) Terrain for RT reflections only. Off: every terrain BLAS goes (no capture, nothing in the TLAS). On: per captured exterior
		// cell (nearest first is not needed: at most a few cells a frame, 2048 triangles each, through the normal BLAS build budget) one
		// BLAS of its 4 quadrants, rebuilt when the cell's land changed (LandSignature). Never in the cell's `blas` (caster filter, chunks).
		const std::int64_t start = Qpc();
		stats_.terrainCells = stats_.terrainBuilt = 0;
		stats_.terrainTriangles = 0;
		stats_.terrainBytes = 0;
		std::uint32_t made = 0;
		// (48e) Behind the loading screen / in the black screen / before the late batch: no cell limit (the deadline still holds).
		const std::uint32_t maxMade = terrainLoadingPrep_ && (transition_ || hold_) ? 4096u : 4u;
		for (auto* list : { &cells_, &retiring_ }) {
			for (auto& cell : *list) {
				if (!terrain_ || cell->interior) {
					if (cell->terrainBlas != RayTracingRT::kInvalidBlas || cell->terrainTried)
						ReleaseTerrain(a_backend, *cell);
					continue;
				}
				// Retiring captures: their cell may be gone (never read); only released with the capture.
				auto* land = (list == &cells_ && cell->cell) ? cell->cell->GetRuntimeData().cellLand : nullptr;
				const void* signature = list == &cells_ ? LandSignature(cell->cell) : cell->terrainSignature;
				if (list == &cells_ && (cell->terrainBlas != RayTracingRT::kInvalidBlas || cell->terrainTried) && signature != cell->terrainSignature)
					ReleaseTerrain(a_backend, *cell);  // the land changed: rebuilt below
				if (cell->terrainBlas == RayTracingRT::kInvalidBlas && !cell->terrainTried && list == &cells_ && made < maxMade && Qpc() < a_deadline) {
					cell->terrainTried = true;
					cell->terrainSignature = signature;
					if (land && land->loadedData) {
						auto chunk = std::make_unique<RayTracingRT::ChunkGeometry>();
						chunk->positions.reserve(4 * 289 * 3);
						chunk->indices.reserve(4 * 16 * 16 * 6);
						for (int q = 0; q < 4; ++q) {
							auto* shape = land->loadedData->geom[q].get();
							if (shape && shape->GetFlags().any(RE::NiAVObject::Flag::kHidden))
								continue;
							// (48f) Capture Materials: the quadrant's material (held by the cell until its terrain goes).
							const std::uint16_t material = AcquireTerrainMaterial(a_backend, shape, *land->loadedData, q);
							if (ReadTerrainQuad(*cell, q, shape, *land->loadedData, *chunk, material)) {
								cell->terrainMaterials[q] = material;
								if (shape)
									Leave(cell->terrainLeft, shape, RayTracingSceneTable::Class::Land, RayTracingSceneTable::Why::ReflectionsOnly);
							} else if (material != RayTracingRT::kNoMaterial)
								a_backend.ReleaseMaterial(material);
						}
						if (chunk->Triangles() > 0) {
							cell->terrainTriangles = chunk->Triangles();
							cell->terrainBlas = a_backend.CreateBlas(std::move(chunk));
							if (cell->terrainBlas == RayTracingRT::kInvalidBlas)
								cell->terrainTriangles = 0;
						}
					}
					++made;
				}
				if (cell->terrainBlas != RayTracingRT::kInvalidBlas) {
					++stats_.terrainCells;
					stats_.terrainTriangles += cell->terrainTriangles;
					if (a_backend.IsBlasBuilt(cell->terrainBlas)) {
						++stats_.terrainBuilt;
						stats_.terrainBytes += a_backend.BlasBytes(cell->terrainBlas);
					}
				}
			}
		}
		stats_.terrainMs = static_cast<float>(static_cast<double>(Qpc() - start) * QpcMs());
		if (made > 0)
			logger::info("[RayTracing] Terrain for reflections: {} cell(s) made this frame, {} with a BLAS ({} built); quadrants so far: {} from the CPU vertex copy, "
						 "{} rebuilt from heights, {} failed",
				made, stats_.terrainCells, stats_.terrainBuilt, stats_.terrainQuadsCpu, stats_.terrainQuadsHeights, stats_.terrainQuadsFailed);
	}

	std::uint32_t Scene::TerrainPending() const
	{
		// (48e)
		if (!terrain_)
			return 0;
		std::uint32_t pending = 0;
		for (const auto& cell : cells_) {
			if (cell->interior || cell->terrainTried || cell->terrainBlas != RayTracingRT::kInvalidBlas || !cell->cell)
				continue;
			const auto* land = cell->cell->GetRuntimeData().cellLand;
			if (land && land->loadedData)
				++pending;
		}
		return pending;
	}

	void Scene::Release(RayTracingRT::Backend& a_backend, Cell& a_cell)
	{
		ReleaseTerrain(a_backend, a_cell);  // (48a)
		for (const auto handle : a_cell.blas)
			a_backend.ReleaseBlas(handle);
		a_cell.blas.clear();
		a_cell.chunkGeometries.clear();
		a_cell.chunkTwoSided.clear();
		for (std::size_t g = 0; g < a_cell.geometries.size(); ++g) {
			const auto& geometry = a_cell.geometries[g];
			auto& roll = RayTracingSceneTable::TheRoll();
			if (a_cell.geometryTraced[g])
				roll.Untrace(geometry.get(), RayTracingSceneTable::Why::NotSeen);
			roll.Drop(geometry.get(), RayTracingSceneTable::Why::NotSeen);  // (another holder says anew what it is)
		}
		a_cell.filterRegistered = false;
		Forget(a_cell.left);
		a_cell.hidden.clear();
		for (auto& entry : a_cell.skinned)
			refGrave_.push_back(std::move(entry.ref));
		a_cell.skinned.clear();
		for (auto& shape : a_cell.ownShapes) {  // (45h)
			IndexGeometry(shape.geometry.get(), false);
			ReleaseShape(a_backend, shape);
		}
		a_cell.ownShapes.clear();
		Bury(a_cell);
		a_cell.geometries.clear();
		a_cell.geometryOwner.clear();
		a_cell.geometryTraced.clear();
		a_cell.tracked.clear();
		a_cell.pending.clear();
		for (int side = 0; side < 2; ++side) {  // (46n)
			a_cell.current[side].reset();
			a_cell.currentGeometries[side].clear();
		}
		for (const auto material : a_cell.materials)
			a_backend.ReleaseMaterial(material);
		a_cell.materials.clear();
	}


	void Scene::ReleaseAll(RayTracingRT::Backend& a_backend)
	{
		for (auto& cell : cells_)
			Release(a_backend, *cell);
		cells_.clear();
		for (auto* list : { &retiring_, &next_ }) {
			for (auto& cell : *list)
				Release(a_backend, *cell);
			list->clear();
		}
		for (auto* list : { &objects_, &retiringObjects_, &leaving_ }) {
			for (auto& object : *list)
				ReleaseObject(a_backend, *object);
			list->clear();
		}
		objectIndex_.clear();
		capturedGeometries_.clear();
		records_.clear();  // (S1.1b)
		trackedRefs_.clear();
		persistent_ = {};
		for (auto& [handle, instance] : windInstances_)  // (47n) every shape released above; anything left is a bookkeeping slip
			a_backend.ReleaseBlas(handle);
		windInstances_.clear();
		for (auto& [key, source] : windSources_)
			a_backend.ReleaseWindSource(source.source);
		windSources_.clear();
		RayTracingWind::SetActive(false);  // (47l) the next UpdateWind switches it on again
		for (auto& [key, mesh] : meshes_)  // every user released above; anything left is a bookkeeping slip
			a_backend.ReleaseBlas(mesh.blas);
		meshes_.clear();
		TakeLoaded(loaded_);  // no cell left: nothing is noted from here on
		loaded_.clear();
		cellRefs_.clear();
		actorRefs_.clear();
		checkList_.clear();
		checkCursor_ = 0;
		cellsReady_ = 0;
		validationCursor_ = 0;
		const auto recaptures = stats_.recaptures;
		const auto maxGather = stats_.maxGatherMs;
		const auto logged = stats_.placementLogged;
		const auto missedDescribed = stats_.missedDescribed, missedCapturable = stats_.missedCapturable, missedRejected = stats_.missedRejected;
		const auto missedPending = stats_.missedPending;
		const auto alphaFailedMesh = stats_.alpha.failedMesh, alphaFailedTexture = stats_.alpha.failedTexture, alphaFailedRecord = stats_.alpha.failedRecord;
		stats_ = {};
		stats_.alpha.failedMesh = alphaFailedMesh;
		stats_.alpha.failedTexture = alphaFailedTexture;
		stats_.alpha.failedRecord = alphaFailedRecord;
		stats_.recaptures = recaptures;
		stats_.maxGatherMs = maxGather;
		stats_.placementLogged = logged;
		stats_.missedDescribed = missedDescribed;
		stats_.missedCapturable = missedCapturable;
		stats_.missedRejected = missedRejected;
		stats_.missedPending = missedPending;
		// A new area: its misses are counted afresh (the log's dedup and cap stay for the session).
		RayTracingCasterFilter::ResetMissed();
		missedJudged_.clear();
		ownStatics_.clear();
		merge_.clear();
		missAsked_.clear();
		for (auto& [frame, geometry] : missAgain_)
			geometryGrave_.push_back(std::move(geometry));
		missAgain_.clear();
	}

	bool Scene::Validate(const Cell& a_cell) const
	{
		// Still the same attached exterior cell. (Reference counts are not compared: characters walking
		// between cells change them all the time; captured references are re-checked one by one instead.)
		if (!a_cell.cell || a_cell.cell->GetFormID() != a_cell.formID)
			return false;
		return a_cell.interior ? InteriorLoaded(a_cell.cell) : a_cell.cell->IsAttached();
	}

	bool Scene::TransformsSettled(RE::TESObjectCELL* a_cell)
	{
		// (46k) Behind the loading screen nothing of the new place has been drawn yet. A cell is captured there only when the
		// 3D of a sample of its static references sits where the references stand (the root's world translate is the
		// reference's position for a static placed in a cell); otherwise it waits (at the latest for the loading screen to close).
		std::vector<RE::NiPointer<RE::TESObjectREFR>> refs;
		{
			auto& data = a_cell->GetRuntimeData();
			RE::BSSpinLockGuard lock(data.spinLock);
			refs.reserve(std::min<std::size_t>(data.references.size(), 96));
			for (const auto& ref : data.references) {
				if (ref)
					refs.push_back(ref);
				if (refs.size() >= 96)
					break;
			}
		}
		std::uint32_t sampled = 0, off = 0;
		for (const auto& ref : refs) {
			if (sampled >= 16)
				break;
			auto* base = ref->GetBaseObject();
			if (!base || !base->Is(RE::FormType::Static) || ref->IsDisabled() || ref->IsDeleted())
				continue;
			auto* root = ref->Get3D();
			if (!root)
				continue;
			++sampled;
			const auto position = ref->GetPosition();
			const auto& at = root->world.translate;
			const float dx = at.x - position.x, dy = at.y - position.y, dz = at.z - position.z;
			const float d2 = dx * dx + dy * dy + dz * dz;
			if (!std::isfinite(d2) || d2 > 16.0f * 16.0f)
				++off;
		}
		return off * 4 <= sampled;  // at most a quarter off (nothing sampled: nothing static to capture yet either way)
	}

	bool Scene::Covers(float a_x, float a_y) const
	{
		for (const auto& cell : cells_) {
			if (cell->interior) {
				if (!cell->hasBounds)
					return true;
				constexpr double kMargin = 1024.0;
				if (a_x >= cell->boundsMin[0] - kMargin && a_x <= cell->boundsMax[0] + kMargin && a_y >= cell->boundsMin[1] - kMargin &&
					a_y <= cell->boundsMax[1] + kMargin)
					return true;
				continue;
			}
			const float x0 = static_cast<float>(cell->x) * kCellUnits, y0 = static_cast<float>(cell->y) * kCellUnits;
			if (a_x >= x0 && a_x < x0 + kCellUnits && a_y >= y0 && a_y < y0 + kCellUnits)
				return true;
		}
		return false;
	}

	bool Scene::InteriorLoaded(const RE::TESObjectCELL* a_cell)
	{
		// (46d) The interior the player stands in counts as loaded even if its state is not "attached" (yet).
		if (a_cell->IsAttached())
			return true;
		auto* player = RE::PlayerCharacter::GetSingleton();
		return player && player->GetParentCell() == a_cell && player->Is3DLoaded();
	}

	void Scene::CloseChunk(RayTracingRT::Backend& a_backend, Cell& a_cell, int a_side)
	{
		// (46n) One side's chunk (S1.1a: SceneCore::CloseChunk).
		RayTracingSceneCore::CloseChunk(a_backend, a_cell, a_side);
	}

	bool Scene::PlaceVertices(RE::BSGeometry* a_shape, const std::uint8_t* a_bytes, std::uint32_t a_count, std::uint32_t a_stride,
		std::uint32_t a_positionOffset, bool a_fullPrecision, double a_originX, double a_originY, std::vector<float>& o_positions, bool a_local)
	{
		// (45e) Placement check and placement: SceneCore::PlaceVertices (S1.1a); the counts and the log stay here.
		RayTracingSceneCore::PlaceResult result;
		// (S1.4a C3, fix SF2) The engine's transform and bound are read first (Read); the placement itself counts in the caller's part. The same values
		// as before, only named.
		std::optional<RayTracingRT::Laps::Scope> readLap(std::in_place, RayTracingRT::Laps::Read);
		const auto xform = RayTracingSceneCore::ToXform(a_shape->world);
		const auto sphere = RayTracingSceneCore::ToSphere(a_shape->worldBound);
		readLap.reset();
		const bool placed = RayTracingSceneCore::PlaceVertices(a_bytes, a_count, a_stride, a_positionOffset, a_fullPrecision, xform, sphere, a_originX, a_originY,
			o_positions, a_local, result);
		switch (result.placement) {
		case RayTracingSceneCore::Placement::Unchecked:
			++stats_.placementUnchecked;
			return placed;
		case RayTracingSceneCore::Placement::Fits:
			++stats_.placementChecked;
			return placed;
		case RayTracingSceneCore::Placement::Fixed:
			++stats_.placementChecked;
			++stats_.placementFixed;
			break;
		case RayTracingSceneCore::Placement::Rejected:
			++stats_.placementChecked;
			++stats_.placementRejected;
			captureWhy_ = RayTracingSceneTable::Why::Placement;
			break;
		}
		const auto& bound = a_shape->worldBound;
		if (stats_.placementLogged < 24) {
			++stats_.placementLogged;
			std::uint64_t descBits = 0;
			if (auto* data = a_shape->GetGeometryRuntimeData().rendererData)
				std::memcpy(&descBits, &data->vertexDesc, sizeof(descBits));
			const bool fixed = result.placement == RayTracingSceneCore::Placement::Fixed;
			logger::warn("[RayTracing] Placement check: '{}' {} (desc 0x{:016X}, stride {}, position at {}, {} positions): "
						 "bound centre ({:.0f}, {:.0f}, {:.0f}) radius {:.0f}, farthest vertex {:.0f} ({} {:.0f})",
				a_shape->name.c_str(), fixed ? "fixed with the other position format" : "left out", descBits, a_stride, a_positionOffset,
				a_fullPrecision ? "float" : "half", bound.center.x, bound.center.y, bound.center.z, bound.radius, result.primary,
				a_fullPrecision ? "as half:" : "as float:", result.alternate);
		}
		return placed;
	}

	bool Scene::ReadMesh(RE::BSTriShape* a_shape, bool a_landscape, RawMesh& o_mesh)
	{
		// (S1.1a) The engine reads (renderer data, the CPU copies, SEH-guarded) here; the layout and index rules in SceneCore.
		auto& skipped = stats_.skipped;
		auto* rendererData = a_shape->GetGeometryRuntimeData().rendererData;
		if (!rendererData || !rendererData->rawVertexData) {
			++skipped.noCpuData;
			captureWhy_ = RayTracingSceneTable::Why::NoCpuCopy;
			return false;
		}
		const auto& counts = a_shape->GetTrishapeRuntimeData();
		const std::uint32_t vertexCount = counts.vertexCount;
		const std::uint32_t triangleCount = counts.triangleCount;
		if (vertexCount == 0) {
			++skipped.badData;
			captureWhy_ = RayTracingSceneTable::Why::BadData;
			return false;
		}
		const std::uint64_t descBits = RayTracingSceneCore::DescBits(rendererData->vertexDesc);
		if (RayTracingSceneCore::MeshLayout(descBits, o_mesh) != RayTracingSceneCore::MeshSkip::None) {
			++skipped.badData;
			captureWhy_ = RayTracingSceneTable::Why::BadData;
			return false;
		}

		// The engine's CPU copy of the vertices, copied out first (bad pointers from mods are skipped).
		o_mesh.vertexBytes.resize(static_cast<std::size_t>(vertexCount) * o_mesh.stride);
		if (!SafeCopy(o_mesh.vertexBytes.data(), rendererData->rawVertexData, o_mesh.vertexBytes.size())) {
			++skipped.badData;
			captureWhy_ = RayTracingSceneTable::Why::BadData;
			return false;
		}
		// Indices: the mesh's own CPU copy (landscape quadrants: the generated grid, SceneCore::MeshFinish).
		const std::uint16_t* indexCopy = nullptr;
		if (!(a_landscape && vertexCount == 289) && rendererData->rawIndexData && triangleCount > 0) {
			static thread_local std::vector<std::uint16_t> copied;
			copied.resize(static_cast<std::size_t>(triangleCount) * 3);
			if (!SafeCopy(copied.data(), rendererData->rawIndexData, copied.size() * sizeof(std::uint16_t))) {
				++skipped.badData;
				captureWhy_ = RayTracingSceneTable::Why::BadData;
				return false;
			}
			indexCopy = copied.data();
		}
		switch (RayTracingSceneCore::MeshFinish(descBits, vertexCount, triangleCount, a_landscape, indexCopy, o_mesh)) {
		case RayTracingSceneCore::MeshSkip::None:
			return true;
		case RayTracingSceneCore::MeshSkip::NoCpuData:
			++skipped.noCpuData;
			captureWhy_ = RayTracingSceneTable::Why::NoCpuCopy;
			return false;
		default:
			++skipped.badData;
			captureWhy_ = RayTracingSceneTable::Why::BadData;
			return false;
		}
	}

	namespace
	{
		/// (53o) What the vertex-colour rule reads of a shape: its Lighting property and flags (S1.1a: SceneCore::VertexColored). SEH-guarded.
		RayTracingSceneCore::ColorFacts ReadColorFacts(RE::BSGeometry* a_shape)
		{
			RayTracingSceneCore::ColorFacts facts;
			__try {
				auto* lighting = netimmerse_cast<RE::BSLightingShaderProperty*>(a_shape->GetGeometryRuntimeData().properties[RE::BSGeometry::States::kEffect].get());
				facts.hasLighting = lighting != nullptr;
				facts.shaderFlags = lighting ? lighting->flags.underlying() : 0;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				facts = {};
			}
			return facts;
		}
	}

	bool Scene::AppendShape(Cell& a_cell, RE::BSTriShape* a_shape, bool a_landscape)
	{
		// (S1.4a C3, fix SF2) Sub-laps on the spec-s14 §8.1 cut line (RtLaps.h): Read = the engine reads (ReadMesh with its MeshLayout /
		// MeshFinish, the two-sided / colour / material facts, the world transform and bound inside PlaceVertices), Process = exactly what S1.4b
		// moves to a job (PlaceVertices' placement, AppendPlaced), Commit = what stays on the render thread (NewRecord, the cell's lists,
		// IndexGeometry, AddRecord, every Backend call). Timing only: the calls and their order are unchanged.
		namespace Laps = RayTracingRT::Laps;
		static thread_local RawMesh mesh;
		{
			Laps::Scope readLap(Laps::Read);
			if (!ReadMesh(a_shape, a_landscape, mesh))
				return false;
		}

		const double originX = static_cast<double>(a_cell.x) * kCellUnits;
		const double originY = static_cast<double>(a_cell.y) * kCellUnits;
		static thread_local std::vector<float> placed;
		{
			Laps::Scope processLap(Laps::Process);  // PlaceVertices books its transform / bound reads as Read itself
			if (!PlaceVertices(a_shape, mesh.vertexBytes.data(), mesh.vertexCount, mesh.stride, mesh.positionOffset, mesh.fullPrecision, originX,
					originY, placed, false))
				return false;
		}

		std::optional<Laps::Scope> lap(std::in_place, Laps::Read);
		const int side = (!a_landscape && IsTwoSided(a_shape)) ? 1 : 0;  // (46n) one-sided and two-sided shapes in separate chunks
		// (48f) Capture Materials: every shape of the cell appends its triangles' attributes (material none when it has no texture), so a chunk's
		// attributes always match its triangles one to one; the shape's material is held by the cell.
		const bool attributes = config_.materials && gatherBackend_ && gatherBackend_->MaterialsEnabled();
		// (S1.1b) The record (S1.2 review S3: before the material, whose row is the record's kind: land quadrants get none). (S6) The cell
		// reference whose 3D is walked (land quadrants: none).
		lap.reset();
		lap.emplace(Laps::Commit);
		auto record = NewRecord(a_landscape ? RayTracingShapeClass::Kind::Terrain : RayTracingShapeClass::Kind::ChunkMember, RayTracingRT::kCategoryCell, false,
			a_landscape ? nullptr : gatherRef_, a_landscape ? nullptr : gatherRoot_);
		lap.reset();
		std::uint16_t material = RayTracingRT::kNoMaterial;
		if (attributes) {
			Laps::Scope readLap(Laps::Read);  // the material facts (its Backend call: Commit)
			material = AcquireShapeMaterial(*gatherBackend_, a_shape, record);
			if (material != RayTracingRT::kNoMaterial)
				a_cell.materials.push_back(material);
		}
		// (S1.1a) Into the chunk: SceneCore::AppendPlaced.
		RayTracingSceneCore::ColorFacts colors;
		const bool countColors = config_.vertexColors && !a_landscape;  // (53o)
		if (countColors)
		{
			Laps::Scope readLap(Laps::Read);
			colors = ReadColorFacts(a_shape);
		}
		const auto geometryIndex = static_cast<std::uint32_t>(a_cell.geometries.size());
		// (fix54m F4) Its vertex normals turned as its vertices were placed (the world smooth start: Backend CreateBlas).
		static thread_local std::vector<std::uint32_t> placedNormals;
		placedNormals.clear();
		if (config_.vertexNormals) {
			Laps::Scope readLap(Laps::Read);
			const auto xform = RayTracingSceneCore::ToXform(a_shape->world);
			RayTracingSceneCore::AppendVertexNormals(mesh, &xform, placedNormals);
		}
		lap.emplace(Laps::Process);  // a full chunk is closed inside (its CreateBlas: Commit)
		RayTracingSceneCore::AppendPlaced(gatherBackend_, a_cell, geometryIndex, mesh, placed, side, attributes, material,
			countColors ? &colors : nullptr, config_.treeVertexColors, config_.vertexNormals ? &placedNormals : nullptr);
		lap.reset();
		lap.emplace(Laps::Commit);
		a_cell.geometries.emplace_back(a_shape);
		a_cell.geometryOwner.push_back(a_landscape ? UINT32_MAX : static_cast<std::uint32_t>(a_cell.tracked.size()) - 1u);  // the reference the gather is at
		a_cell.geometryTraced.push_back(0);
		IndexGeometry(a_shape, true);
		AddRecord(a_shape, std::move(record));  // (S1.1b)
		a_cell.triangles += mesh.triangleCount;
		if (a_cell.interior)
			a_cell.AddBounds(a_shape->worldBound);  // (46c)
		if (a_landscape)
			++a_cell.landQuads;
		else
			++a_cell.shapes;
		return true;
	}


	namespace
	{
		struct RawAlphaSource
		{
			ID3D11Texture2D* texture;
			ID3D11ShaderResourceView* view;
			float materialAlpha;
			float uv[4];
		};

		/// (45h) The material's diffuse texture and texcoord transform; false instead of a crash if a
		/// mod left a bad pointer.
		bool ReadAlphaSource(RE::BSLightingShaderProperty* a_lighting, RawAlphaSource& o_source)
		{
			__try {
				auto* material = static_cast<RE::BSLightingShaderMaterialBase*>(a_lighting->material);
				if (!material)
					return false;
				RE::NiSourceTexture* source = material->diffuseTexture.get();
				if (!source || !source->rendererTexture)
					return false;
				o_source.texture = source->rendererTexture->texture;
				o_source.view = source->rendererTexture->resourceView;
				o_source.materialAlpha = material->materialAlpha;
				o_source.uv[0] = material->texCoordOffset[0].x;
				o_source.uv[1] = material->texCoordOffset[0].y;
				o_source.uv[2] = material->texCoordScale[0].x;
				o_source.uv[3] = material->texCoordScale[0].y;
				return o_source.texture != nullptr && o_source.view != nullptr;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}

		// (47h) Blend-only shapes traced as cut-outs (Cut-outs setting): a material at least this opaque, and this alpha threshold.
		constexpr float kBlendCutoutMinMaterialAlpha = 254.0f / 255.0f;

		/// (47h) The diffuse texture keeps an alpha channel (a blend-only shape's shape is in it). BC1 counts as none.
		bool TextureHasAlpha(ID3D11Texture2D* a_texture)
		{
			__try {
				D3D11_TEXTURE2D_DESC desc{};
				a_texture->GetDesc(&desc);
				return RayTracingSceneCore::FormatHasAlpha(desc.Format);  // (S1.1a) the list: SceneCore
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}
	}

	namespace
	{
		/// (S1.1a) What GetAlphaSource reads of a shape (SceneCore::AlphaFacts); a_allowBlend: the texture format is read for blend-only shapes.
		RayTracingSceneCore::AlphaFacts ReadAlphaFacts(RE::BSGeometry* a_geometry, bool a_allowBlend)
		{
			RayTracingSceneCore::AlphaFacts facts;
			const auto& runtime = a_geometry->GetGeometryRuntimeData();
			auto* lighting = netimmerse_cast<RE::BSLightingShaderProperty*>(runtime.properties[RE::BSGeometry::States::kEffect].get());
			auto* alpha = netimmerse_cast<RE::NiAlphaProperty*>(runtime.properties[RE::BSGeometry::States::kProperty].get());
			facts.hasLighting = lighting != nullptr;
			facts.hasAlphaProperty = alpha != nullptr;
			if (!lighting || !alpha)
				return facts;
			facts.alphaFlags = alpha->alphaFlags;
			facts.alphaThreshold = alpha->alphaThreshold;
			facts.shaderFlags = lighting->flags.underlying();
			// Read no further than the rules look (the engine reads stop where GetAlphaSource returned before the seam).
			const bool testing = RayTracingSceneCore::AlphaTesting(facts.alphaFlags);
			const bool blendOnly = a_allowBlend && !testing && RayTracingSceneCore::AlphaBlending(facts.alphaFlags);
			if (!testing && !blendOnly)
				return facts;
			auto* rendererData = runtime.rendererData;
			facts.hasRendererData = rendererData != nullptr;
			if (!rendererData)
				return facts;
			facts.vertexDesc = RayTracingSceneCore::DescBits(rendererData->vertexDesc);
			if (!(RayTracingSceneCore::Vertex::Flags(facts.vertexDesc) & RayTracingSceneCore::Vertex::VF_UV))
				return facts;
			RawAlphaSource raw{};
			facts.sourceRead = ReadAlphaSource(lighting, raw);
			if (!facts.sourceRead)
				return facts;
			facts.texture = raw.texture;
			facts.view = raw.view;
			facts.materialAlpha = raw.materialAlpha;
			std::copy_n(raw.uv, 4, facts.uv);
			if (blendOnly && raw.materialAlpha >= kBlendCutoutMinMaterialAlpha)
				facts.textureHasAlpha = TextureHasAlpha(raw.texture);
			return facts;
		}
	}

	bool Scene::GetAlphaSource(RE::BSGeometry* a_geometry, AlphaSource& o_source, bool a_allowBlend)
	{
		if (!a_geometry)
			return false;
		// (S1.1a) The rules: SceneCore::AlphaSourceFrom.
		return RayTracingSceneCore::AlphaSourceFrom(ReadAlphaFacts(a_geometry, a_allowBlend), a_allowBlend, strictAlphaStatic.load(), o_source);
	}

	namespace
	{
		/// (48g) The shape's own emissive colour x multiplier (only with the OwnEmit flag, as the Lighting shader; SEH-guarded).
		/// (48h) Also what Lighting.hlsl's EmitColor / glow map get ("Material Hits: Glow"): with OwnEmit, External Emittance (a_source: the
		/// reference's source form colour when found, else the property's colour) or the glow-map technique, the colour and multiplier, and
		/// the glow texture. ownProduct stays exactly 48g's value (the Glow switch's off path).
		void ReadEmission(RE::BSLightingShaderProperty* a_lighting, const float* a_source, RayTracingRT::MaterialEmission& o_emission)
		{
			__try {
				using F = RE::BSShaderProperty::EShaderPropertyFlag;
				const RE::NiColor* color = a_lighting->emissiveColor;
				const float mult = a_lighting->emissiveMult;
				const bool own = a_lighting->flags.any(F::kOwnEmit);
				if (own && color) {
					o_emission.ownProduct[0] = color->red * mult;
					o_emission.ownProduct[1] = color->green * mult;
					o_emission.ownProduct[2] = color->blue * mult;
				}
				const bool external = a_lighting->flags.any(F::kExternalEmittance);
				auto* base = static_cast<RE::BSLightingShaderMaterialBase*>(a_lighting->material);
				const bool glowMap = base && base->GetFeature() == RE::BSShaderMaterial::Feature::kGlowMap;
				if (!own && !external && !glowMap)
					return;
				const float* rgb = (external && a_source) ? a_source : (color ? &color->red : nullptr);
				if (!rgb)
					return;
				o_emission.emits = true;
				o_emission.color[0] = rgb[0];
				o_emission.color[1] = rgb[1];
				o_emission.color[2] = rgb[2];
				o_emission.mult = mult;
				o_emission.source = (external && a_source) ? a_source : nullptr;
				if (glowMap) {
					o_emission.glowMap = true;
					auto* glow = static_cast<RE::BSLightingShaderMaterialGlowmap*>(base)->glowTexture.get();
					if (glow && glow->rendererTexture && glow->rendererTexture->texture && glow->rendererTexture->resourceView) {
						o_emission.glowTexture = glow->rendererTexture->texture;
						o_emission.glowView = glow->rendererTexture->resourceView;
					}
				}
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				o_emission = RayTracingRT::MaterialEmission{};
			}
		}

		/// (48h) External Emittance: the colour of the reference's emittance source (XEMI: a light or a region). Forms live for the session,
		/// so the pointer can be re-read at runtime (the time of day changes the colour). Null when the shape has no such source.
		const float* FindEmittanceSource(RE::BSGeometry* a_geometry, RE::BSLightingShaderProperty* a_lighting, const void** o_region = nullptr)
		{
			if (o_region)
				*o_region = nullptr;
			auto* ref = a_geometry->GetUserData();
			if (!ref)
				return nullptr;
			const auto* extra = ref->extraList.GetByType<RE::ExtraEmittanceSource>();
			if (!extra || !extra->source)
				return nullptr;
			const float* source = nullptr;
			if (auto* light = extra->source->As<RE::TESObjectLIGH>())
				source = &light->emittanceColor.red;
			else if (auto* region = extra->source->As<RE::TESRegion>()) {
				source = &region->emittanceColor.red;
				if (o_region)
					*o_region = region;  // (53o) Window Light Glass
			}
			// Diagnostics: the first few, with whether the game pointed the property's colour at that source.
			static std::atomic<std::uint32_t> logged{ 0 };
			if (source && logged.fetch_add(1) < 8)
				logger::info("[RayTracing] Reflection materials: External Emittance source {:08X} ({}), the shape's colour pointer {} it", extra->source->GetFormID(),
					extra->source->Is(RE::FormType::Light) ? "light" : "region",
					static_cast<const void*>(a_lighting->emissiveColor) == static_cast<const void*>(source) ? "points at" : "does not point at");
			return source;
		}

		/// (48h) The shape's emission for AcquireMaterial (OwnEmit / External Emittance / glow map; see ReadEmission).
		void ReadShapeEmission(RE::BSGeometry* a_geometry, RE::BSLightingShaderProperty* a_lighting, RayTracingRT::MaterialEmission& o_emission)
		{
			o_emission = {};
			if (!a_geometry || !a_lighting)
				return;
			const float* source = nullptr;
			const void* region = nullptr;
			if (a_lighting->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kExternalEmittance))
				source = FindEmittanceSource(a_geometry, a_lighting, &region);
			ReadEmission(a_lighting, source, o_emission);
			if (o_emission.source == source && source)
				o_emission.region = region;  // (53o)
		}

		/// (53o) TruePBR.cpp's rule: a True PBR shape carries kVertexLighting and a material of feature default or landscape LOD blend (SEH-guarded).
		bool IsTruePbr(RE::BSLightingShaderProperty* a_lighting)
		{
			__try {
				if (!a_lighting->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kVertexLighting) || !a_lighting->material)
					return false;
				const auto feature = a_lighting->material->GetFeature();
				return feature == RE::BSShaderMaterial::Feature::kDefault || feature == RE::BSShaderMaterial::Feature::kMultiTexLandLODBlend;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}

		/// (53o) A True PBR landscape quad's six tiles (BSLightingShaderMaterialPBRLandscape::landscapeBaseColorTextures, tile 0 first) and o_pad =
		/// kMatPadPbrQuad | the PBR tiles' bits. False when the material is not of that class (SEH-guarded).
		bool ReadPbrLandscapeTextures(RE::BSLightingShaderProperty* a_lighting, RayTracingRT::TerrainLayerSource& o_layers, std::uint32_t& o_pad)
		{
			__try {
				if (!BSLightingShaderMaterialPBRLandscape::IsInstance(a_lighting->material))
					return false;
				auto* land = static_cast<BSLightingShaderMaterialPBRLandscape*>(a_lighting->material);
				const std::uint32_t tiles = std::min<std::uint32_t>(land->numLandscapeTextures, BSLightingShaderMaterialPBRLandscape::NumTiles);
				std::uint32_t pad = RayTracingRT::Backend::kMatPadPbrQuad;
				for (std::uint32_t i = 0; i < tiles && i < 6; ++i) {
					RE::NiSourceTexture* source = land->landscapeBaseColorTextures[i].get();
					if (source && source->rendererTexture && source->rendererTexture->texture && source->rendererTexture->resourceView) {
						o_layers.texture[i] = source->rendererTexture->texture;
						o_layers.view[i] = source->rendererTexture->resourceView;
					}
					if (land->isPbr[i])
						pad |= 1u << (RayTracingRT::Backend::kMatPadPbrLayerShift + i);
				}
				o_pad = pad;
				return o_layers.texture[0] != nullptr;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				o_layers = {};
				return false;
			}
		}

		/// (48f) A landscape quadrant's six layer textures: the material's base diffuse and its blended layers (SEH-guarded).
		bool ReadLandscapeTextures(RE::BSLightingShaderProperty* a_lighting, RayTracingRT::TerrainLayerSource& o_layers)
		{
			__try {
				auto* base = static_cast<RE::BSLightingShaderMaterialBase*>(a_lighting->material);
				if (!base || base->GetFeature() != RE::BSShaderMaterial::Feature::kMultiTexLandLODBlend)
					return false;
				auto* land = static_cast<RE::BSLightingShaderMaterialLandscape*>(base);
				auto take = [&](RE::NiSourceTexture* a_source, int a_slot) {
					if (a_source && a_source->rendererTexture && a_source->rendererTexture->texture && a_source->rendererTexture->resourceView) {
						o_layers.texture[a_slot] = a_source->rendererTexture->texture;
						o_layers.view[a_slot] = a_source->rendererTexture->resourceView;
					}
				};
				take(land->diffuseTexture.get(), 0);
				const std::uint32_t layers = std::min<std::uint32_t>(land->numLandscapeTextures, 5);
				for (std::uint32_t i = 0; i < layers; ++i)
					take(land->landscapeDiffuseTexture[i].get(), static_cast<int>(i) + 1);
				return o_layers.texture[0] != nullptr;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}
	}

	namespace
	{
		/// (S1.1a) What AcquireShapeMaterial reads of a shape (SceneCore::MaterialFacts): the diffuse texture and texcoord transform, the emission
		/// (OwnEmit / External Emittance / glow map) and True PBR.
		RayTracingSceneCore::MaterialFacts ReadMaterialFacts(RE::BSGeometry* a_geometry, bool a_pbrMaterials)
		{
			RayTracingSceneCore::MaterialFacts facts;
			const auto& runtime = a_geometry->GetGeometryRuntimeData();
			auto* lighting = netimmerse_cast<RE::BSLightingShaderProperty*>(runtime.properties[RE::BSGeometry::States::kEffect].get());
			facts.hasLighting = lighting != nullptr;
			if (!lighting)
				return facts;
			RawAlphaSource raw{};
			facts.sourceRead = ReadAlphaSource(lighting, raw);
			if (!facts.sourceRead)
				return facts;
			facts.texture = raw.texture;
			facts.view = raw.view;
			std::copy_n(raw.uv, 4, facts.uv);
			// (48g) Its own emissive colour x multiplier (OwnEmit shapes: lamps, glowing objects). (48h) Plus Lighting.hlsl's EmitColor and glow
			// map for "Material Hits: Glow" (External Emittance windows, glow-map shapes; the glow texture gets its own copy).
			ReadShapeEmission(a_geometry, lighting, facts.emission);
			facts.truePbr = a_pbrMaterials && IsTruePbr(lighting);  // read only when it counts
			return facts;
		}
	}

	std::uint16_t Scene::AcquireShapeMaterial(RayTracingRT::Backend& a_backend, RE::BSGeometry* a_geometry, const RayTracingShapeClass::ShapeRecord& a_record) const
	{
		// (48f) The diffuse texture the Lighting shader samples, with its texcoord transform (ReadAlphaSource reads the same fields). (S1.2 review
		// S3 / S4) The row of the record's kind decides whether one is wanted (before the engine reads) and what is acquired.
		const auto switches = MaterialSwitchesOf();
		if (!a_geometry || !RayTracingSceneCore::MaterialWanted(a_backend, switches, a_record))
			return RayTracingRT::kNoMaterial;
		// (S1.1a) The engine reads here, the acquire in SceneCore::AcquireShapeMaterial.
		return RayTracingSceneCore::AcquireShapeMaterial(a_backend, switches, a_record, ReadMaterialFacts(a_geometry, config_.pbrMaterials));
	}

	std::uint16_t Scene::AcquireTerrainMaterial(RayTracingRT::Backend& a_backend, RE::BSTriShape* a_shape, const RE::TESObjectLAND::LoadedLandData& a_land, int a_quad) const
	{
		// (S1.2 review S4) The terrain row's conditions before the reads (SceneCore::TerrainMaterialWanted), its pad in AcquireTerrain.
		const auto switches = MaterialSwitchesOf();
		if (!a_shape || !RayTracingSceneCore::TerrainMaterialWanted(a_backend, switches))
			return RayTracingRT::kNoMaterial;
		auto* lighting = netimmerse_cast<RE::BSLightingShaderProperty*>(a_shape->GetGeometryRuntimeData().properties[RE::BSGeometry::States::kEffect].get());
		RayTracingRT::TerrainLayerSource layers{};
		// (53o) Shading Matches Screen: True PBR. A PBR landscape quad (BSLightingShaderMaterialPBRLandscape) keeps its six tiles in its own list
		// (the vanilla layout read below shifts them by one there) and which of them are PBR.
		std::uint32_t pad = 0;
		const bool pbrQuad = config_.pbrMaterials && lighting && ReadPbrLandscapeTextures(lighting, layers, pad);
		if (!pbrQuad) {
			layers = {};
			pad = 0;
			if (!lighting || !ReadLandscapeTextures(lighting, layers))
				return RayTracingRT::kNoMaterial;
		}
		// The quadrant's average vertex colour (the landscape shader tints its layers with it): SceneCore::TerrainTint (S1.1a).
		// (S1.2) The Terrain row of the one policy (SceneCore::AcquireTerrain).
		return RayTracingSceneCore::AcquireTerrain(a_backend, switches, layers, RayTracingSceneCore::TerrainTint(&a_land.colors[a_quad][0][0]), pad);
	}

	RayTracingSceneTable::Answer Scene::Judge(RE::BSGeometry* a_geometry, const RayTracingSceneTable::Kind& a_owner, const RayTracingSceneTable::State& a_on)
	{
		const auto& runtime = a_geometry->GetGeometryRuntimeData();
		auto* lighting = netimmerse_cast<RE::BSLightingShaderProperty*>(runtime.properties[RE::BSGeometry::States::kEffect].get());
		auto* alpha = netimmerse_cast<RE::NiAlphaProperty*>(runtime.properties[RE::BSGeometry::States::kProperty].get());
		RayTracingSceneTable::Facts facts;
		facts.type = static_cast<std::uint8_t>(a_geometry->GetType().get());
		facts.lighting = lighting != nullptr;
		facts.shaderFlags = lighting ? static_cast<std::uint64_t>(lighting->flags.underlying()) : 0;
		facts.skinned = runtime.skinInstance != nullptr;
		if (alpha) {
			facts.alphaTest = alpha->GetAlphaTesting();
			facts.alphaBlend = alpha->GetAlphaBlending();
			facts.alphaThreshold = alpha->alphaThreshold;
		}
		facts.radius = a_geometry->worldBound.radius;
		struct Reads
		{
			RE::BSGeometry* geometry;
			RE::BSLightingShaderProperty* lighting;
			bool skinned;
			bool Invisible() const { return MaterialAlphaZero(lighting); }
			bool Plant() const { return IsVegetation(geometry); }
			bool WindowMask() const { return IsWindowMask(geometry); }
			bool Readable() const
			{
				if (skinned) {  // its vertices are the skin partition's: read by the skinning capture
					RawAlphaSource raw{};
					return lighting && ReadAlphaSource(lighting, raw);
				}
				AlphaSource source;
				return GetAlphaSource(geometry, source, true);
			}
			bool Billboard() const
			{
				for (auto* parent = geometry->parent; parent; parent = parent->parent)
					if (netimmerse_cast<RE::NiBillboardNode*>(parent))
						return true;
				return false;
			}
			bool Hair() const { return false; }
			bool Physics() const { return false; }
			bool FacePart() const { return false; }
		};
		return RayTracingSceneTable::Judge(facts, a_owner, a_on, Reads{ a_geometry, lighting, facts.skinned });
	}


	MissReason BucketOf(RayTracingSceneTable::Class a_class)
	{
		using RayTracingSceneTable::Class;
		switch (a_class) {
		case Class::OtherShader:
			return MissReason::NotLighting;
		case Class::Skin:
		case Class::SkinCutout:
			return MissReason::Skinned;
		case Class::Decal:
			return MissReason::Decal;
		case Class::Billboard:
			return MissReason::Billboard;
		case Class::UntracedCutout:
			return MissReason::AlphaTested;
		default:
			return MissReason::Other;
		}
	}

	void Scene::Count(const RayTracingSceneTable::Answer& a_answer)
	{
		using RayTracingSceneTable::Class;
		auto& skipped = stats_.skipped;
		skipped.alphaUnusable += a_answer.cutoutUnread ? 1u : 0u;
		switch (a_answer.cls) {
		case Class::Solid:
			break;
		case Class::SolidEdges:
			++skipped.cutoutAsOpaque;
			break;
		case Class::Cutout:
		case Class::PlantCutout:
		case Class::WindowMask:
			++skipped.alphaAnyHit;
			break;
		case Class::BlendCutout:
			++skipped.alphaBlendedTraced;
			break;
		case Class::OtherShader:
			++skipped.notLighting;
			break;
		case Class::Skin:
		case Class::SkinCutout:
			++skipped.skinned;
			break;
		case Class::Decal:
			++skipped.decals;
			break;
		case Class::NoCastFlag:
			++skipped.noShadow;
			break;
		case Class::Refraction:
			++skipped.refraction;
			break;
		case Class::Billboard:
			++skipped.billboard;
			break;
		case Class::Blended:
			++skipped.alphaBlended;
			break;
		case Class::UntracedCutout:
			++skipped.alphaTested;
			break;
		default:
			++skipped.otherGeometry;
			break;
		}
	}

	namespace
	{
		/// A static that needs instances of its own: a part the physics moves (a node below the root with its own collision object: hinged signs), or one
		/// a switch node shows and hides.
		bool PartsMove(RE::NiAVObject* a_object, int a_depth = 0)
		{
			auto* node = a_object ? a_object->AsNode() : nullptr;
			if (!node || a_depth > 16)
				return false;
			if ((a_depth > 0 && node->collisionObject) || netimmerse_cast<RE::NiSwitchNode*>(node))
				return true;
			for (auto& child : node->GetChildren())
				if (PartsMove(child.get(), a_depth + 1))
					return true;
			return false;
		}
	}

	bool Scene::CaptureResumable(Cell& a_cell, const RE::TESObjectREFR* a_ref, RE::NiAVObject* a_root, std::int64_t a_deadline)
	{
		gatherRef_ = a_ref;  // (S1.2 review S6) the owner its shapes' records keep
		gatherRoot_ = a_root;
		leafIndex_ = 0;
		leafSkip_ = a_cell.shapeSkip;
		gatherAborted_ = false;
		gatherDeadline_ = a_deadline;
		RayTracingSceneWalk::Walk(a_root, false, [&](const RayTracingSceneWalk::Met& a_met) { return CaptureLeaf(a_cell, a_met); });
		if (gatherAborted_) {
			gatherAborted_ = false;
			a_cell.shapeSkip = leafIndex_;
			a_cell.resumeRoot = a_root;
			return false;
		}
		a_cell.shapeSkip = 0;
		a_cell.resumeRoot = nullptr;
		return true;
	}

	RayTracingSceneTable::Answer Scene::Meet(const RayTracingSceneWalk::Met& a_met, const RayTracingSceneTable::Kind& a_kind, std::vector<RE::NiPointer<RE::BSGeometry>>& io_left,
		std::vector<HiddenNode>& io_hidden, const RE::NiAVObject* a_root, const RE::TESObjectREFR* a_ref)
	{
		// The table's answer for a shape the walk met, and its entry in the roll when it is not taken here.
		using RayTracingSceneTable::Why;
		auto answer = Judge(a_met.geometry, a_kind, TableState());
		Count(answer);
		if (a_met.hiddenBy) {
			if (io_hidden.empty() || io_hidden.back().node.get() != a_met.hiddenBy)
				io_hidden.push_back({ RE::NiPointer<RE::NiAVObject>(a_met.hiddenBy), a_root, a_ref });
			++stats_.skipped.hidden;
			answer.why = RayTracingSceneTable::NotDrawn(true, false);  // taken when it shows (Unhidden)
		}
		if (OnSkinPath(answer))
			Leave(io_left, a_met.geometry, answer.cls, Why::Building);  // the characters' path says from here on what becomes of it
		else if (!answer.Traced())
			Leave(io_left, a_met.geometry, answer.cls, answer.why);
		return answer;
	}

	void Scene::Leave(std::vector<RE::NiPointer<RE::BSGeometry>>& io_left, RE::BSGeometry* a_geometry, RayTracingSceneTable::Class a_class, RayTracingSceneTable::Why a_why)
	{
		RayTracingSceneTable::TheRoll().Hold(a_geometry, a_class, a_why);
		io_left.emplace_back(a_geometry);
	}

	void Scene::Forget(std::vector<RE::NiPointer<RE::BSGeometry>>& io_left)
	{
		for (auto& geometry : io_left) {
			RayTracingSceneTable::TheRoll().Drop(geometry.get());
			geometryGrave_.push_back(std::move(geometry));
		}
		io_left.clear();
	}

	bool Scene::CaptureLeaf(Cell& a_cell, const RayTracingSceneWalk::Met& a_met)
	{
		// (45j) Resumable capture: shapes before the resume point were taken last frame; past the
		// deadline (after at least one shape) the rest waits for the next frame.
		const std::uint32_t leaf = leafIndex_++;
		if (leaf < leafSkip_)
			return true;
		if (leaf > leafSkip_ && Qpc() >= gatherDeadline_) {
			gatherAborted_ = true;
			leafIndex_ = leaf;
			return false;
		}
		using RayTracingSceneTable::Follow;
		auto* const a_geometry = a_met.geometry;
		const auto answer = Meet(a_met, { Follow::Baked }, a_cell.left, a_cell.hidden, gatherRoot_, gatherRef_);
		if (OnSkinPath(answer) && (a_cell.skinned.empty() || a_cell.skinned.back().root.get() != gatherRoot_))
			a_cell.skinned.push_back({ RE::NiPointer<RE::TESObjectREFR>(const_cast<RE::TESObjectREFR*>(gatherRef_)), RE::NiPointer<RE::NiAVObject>(const_cast<RE::NiAVObject*>(gatherRoot_)),
				{ Follow::Baked } });
		if (!answer.Traced() || OnSkinPath(answer))
			return true;
		auto why = RayTracingSceneTable::Why::GeometryUnread;
		auto* shape = a_geometry->AsTriShape();
		if (!shape) {
			Leave(a_cell.left, a_geometry, answer.cls, why);
			return true;
		}
		if (answer.Cutout() || Sways(shape)) {
			// (45h) Its own BLAS (shared per mesh) and instance, like an object.
			// (S1.4a C3, fix SF2) It stays on the render thread in S1.4b (its BLAS is shared per mesh through the mesh cache; spec-s14 §8.1): Commit,
			// its engine reads Read (Scene::CaptureAlphaShape).
			std::optional<RayTracingRT::Laps::Scope> ownLap(std::in_place, RayTracingRT::Laps::Commit);
			ObjectShape own;
			if (gatherBackend_ && CaptureOwn(*gatherBackend_, shape, answer, { Follow::Baked }, answer.Cutout() ? RayTracingRT::kCategoryAlpha : RayTracingRT::kCategoryTree, gatherRef_, gatherRoot_, true, own, why)) {
				IndexGeometry(shape, true);
				a_cell.ownShapes.push_back(std::move(own));
				++a_cell.shapes;
				if (a_cell.interior) {
					a_cell.AddBounds(shape->worldBound);  // (46c)
					if (answer.cls == RayTracingSceneTable::Class::WindowMask)
						++stats_.windowMasks;
				}
				return true;
			}
		} else {
			captureWhy_ = RayTracingSceneTable::Why::BadData;
			if (AppendShape(a_cell, shape, false)) {
				RayTracingSceneTable::TheRoll().Hold(shape, answer.cls, RayTracingSceneTable::Why::Building);
				return true;
			}
			why = captureWhy_;
		}
		Leave(a_cell.left, a_geometry, answer.cls, why);
		return true;
	}

	std::vector<RE::NiPointer<RE::TESObjectREFR>> Scene::LoadedActors() const
	{
		std::vector<RE::NiPointer<RE::TESObjectREFR>> out;
		out.reserve(actorRefs_.size());
		for (const auto& [ref, held] : actorRefs_)
			if (held->Get3D() && !held->IsDeleted())
				out.push_back(held);
		return out;
	}

	std::vector<SkinnedRef> Scene::SkinnedRefs() const
	{
		std::vector<SkinnedRef> out;
		ankerl::unordered_dense::set<const RE::TESObjectREFR*> seen;
		auto add = [&](const RE::NiPointer<RE::TESObjectREFR>& a_ref, const RE::NiAVObject* a_root, const RayTracingSceneTable::Kind& a_kind) {
			if (a_ref && !a_ref->IsDisabled() && !a_ref->IsDeleted() && a_ref->Get3D() == a_root && seen.insert(a_ref.get()).second)
				out.push_back({ a_ref, RE::NiPointer<RE::NiAVObject>(const_cast<RE::NiAVObject*>(a_root)), a_kind });
		};
		for (const auto& cell : cells_)
			for (const auto& entry : cell->skinned)
				add(entry.ref, entry.root.get(), entry.kind);
		for (const auto& object : objects_)
			if (object->skinned)
				add(object->ref, object->root, object->tableKind);
		return out;
	}

	bool Scene::Sways(
RE::BSGeometry* a_geometry)
	{
		auto* lighting = netimmerse_cast<RE::BSLightingShaderProperty*>(a_geometry->GetGeometryRuntimeData().properties[RE::BSGeometry::States::kEffect].get());
		return lighting && lighting->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kTreeAnim);
	}

	bool Scene::CaptureAlphaShape(RayTracingRT::Backend& a_backend, RE::BSTriShape* a_shape, bool a_allowNewMeshes, const RayTracingShapeClass::ShapeRecord& a_record,
		ObjectShape& o_shape)
	{
		auto& alphaStats = stats_.alpha;
		AlphaSource source;
		// (S1.4a C3, fix SF2) Inside a capture session (RtLaps.h) the engine reads below count as Read; the rest stays in the caller's part
		// (Commit for a cut-out inside a cell: CaptureObject).
		std::optional<RayTracingRT::Laps::Scope> readLap(std::in_place, RayTracingRT::Laps::Read);
		// (47h) true: a blend-only shape reaches here only through the table (Class::BlendCutout) under the Cut-outs setting.
		if (!GetAlphaSource(a_shape, source, true)) {
			++alphaStats.failedTexture;
			return false;
		}
		auto* data = a_shape->GetGeometryRuntimeData().rendererData;
		const auto& counts = a_shape->GetTrishapeRuntimeData();
		const MeshKey key{ data, counts.vertexCount, counts.triangleCount, static_cast<std::uint8_t>(source.vertexAlpha ? 2 : 1) };
		if (!a_allowNewMeshes && !meshes_.contains(key))
			captureWhy_ = RayTracingSceneTable::Why::Budget;
		readLap.reset();
		// (S1.1a) The BLAS / texture / record / material: SceneCore::CaptureAlphaShape; the engine mesh is read through the reader only when new.
		RayTracingSceneCore::MeshReader reader;
		reader.read = [&](RawMesh& o_mesh) {
			RayTracingRT::Laps::Scope meshLap(RayTracingRT::Laps::Read);
			return ReadMesh(a_shape, false, o_mesh);
		};
		reader.place = [&](const RawMesh& a_mesh, std::vector<float>& o_local) {
			return PlaceVertices(a_shape, a_mesh.vertexBytes.data(), a_mesh.vertexCount, a_mesh.stride, a_mesh.positionOffset, a_mesh.fullPrecision, 0.0, 0.0, o_local, true);
		};
		const RayTracingSceneCore::CaptureConfig config{ config_.materials, config_.vertexColors, config_.treeVertexColors, config_.leafCopy };
		RayTracingSceneCore::ColorFacts colors{};
		if (config_.vertexColors) {
			RayTracingRT::Laps::Scope colorLap(RayTracingRT::Laps::Read);
			colors = ReadColorFacts(a_shape);
		}
		// (48h) The emission the cut-out's material gets: read only once the texture and record are made (as before the seam).
		const std::function<RayTracingRT::MaterialEmission()> emission = [&] {
			RayTracingRT::Laps::Scope emissionLap(RayTracingRT::Laps::Read);
			RayTracingRT::MaterialEmission value{};
			auto* lighting = netimmerse_cast<RE::BSLightingShaderProperty*>(a_shape->GetGeometryRuntimeData().properties[RE::BSGeometry::States::kEffect].get());
			ReadShapeEmission(a_shape, lighting, value);
			return value;
		};
		RayTracingSceneCore::ShapeState state;
		if (!RayTracingSceneCore::CaptureAlphaShape(a_backend, meshes_, config,
				RayTracingSceneCore::AlphaCaptureStats{ alphaStats.failedMesh, alphaStats.failedTexture, alphaStats.failedRecord, alphaStats.meshTriangles, stats_.objects.overBudget },
				key, counts.triangleCount, a_allowNewMeshes, reader, source, colors, emission, MaterialSwitchesOf(), a_record, state))
			return false;
		o_shape = ObjectShape{};
		static_cast<RayTracingSceneCore::ShapeState&>(o_shape) = state;
		o_shape.geometry = RE::NiPointer<RE::BSGeometry>(a_shape);
		MarkWindCandidate(o_shape, a_shape);  // (47l)
		return true;
	}

	void Scene::ReleaseShape(RayTracingRT::Backend& a_backend, ObjectShape& a_shape)
	{
		if (a_shape.geometry) {
			auto& roll = RayTracingSceneTable::TheRoll();
			if (a_shape.registered)
				roll.Untrace(a_shape.geometry.get(), RayTracingSceneTable::Why::NotSeen);
			roll.Drop(a_shape.geometry.get());
		}
		a_shape.registered = false;
		// (47l) Its wind BLAS (before the frozen mesh: an alpha wind BLAS traces with the frozen mesh's texcoords).
		ReleaseWind(a_backend, a_shape);
		const auto it = meshes_.find(a_shape.key);
		if (it != meshes_.end() && --it->second.users == 0) {
			a_backend.ReleaseBlas(it->second.blas);
			auto& triangles = a_shape.key.kind ? stats_.alpha.meshTriangles : stats_.objects.meshTriangles;
			triangles -= std::min<std::uint64_t>(triangles, it->second.triangles);
			meshes_.erase(it);
		}
		if (a_shape.info != RayTracingRT::kInvalidAlphaInfo)
			a_backend.ReleaseAlphaInfo(a_shape.info);
		if (a_shape.texture != RayTracingRT::kInvalidAlphaTexture)
			a_backend.ReleaseAlphaTexture(a_shape.texture);
		a_shape.info = RayTracingRT::kInvalidAlphaInfo;
		a_shape.texture = RayTracingRT::kInvalidAlphaTexture;
		if (a_shape.material != RayTracingRT::kNoMaterial)
			a_backend.ReleaseMaterial(a_shape.material);  // (48f)
		a_shape.material = RayTracingRT::kNoMaterial;
		a_shape.ready = false;
		a_shape.shown = false;
		if (a_shape.geometry)
			DropRecord(a_shape.geometry.get());  // (S1.1b)
		// (45j) The engine object is dropped later, a bounded number per frame (DrainGraves).
		if (a_shape.geometry)
			geometryGrave_.push_back(std::move(a_shape.geometry));
	}

	void Scene::AppendShapeInstance(const ObjectShape& a_shape, RayTracingRT::InstanceCategory a_category, std::uint32_t a_refID, bool a_expected,
		std::vector<RayTracingRT::Instance>& o_instances)
	{
		if (a_shape.away != RayTracingSceneTable::Why::None)
			return;
		const auto* geometry = a_shape.geometry.get();
		// (S1.1a) The instance: SceneCore::AppendShapeInstance.
		RayTracingSceneCore::AppendShapeInstance(a_shape, a_category, RayTracingSceneCore::ToXform(geometry->world), a_refID, a_expected,
			RayTracingSceneCore::ToSphere(geometry->worldBound), a_expected ? geometry->name.c_str() : nullptr, o_instances);
	}

	// ---------------------------------------------------------------------------------------------
	// (45e) Objects: doors / activators / movable statics, items, opaque parts of trees and plants.
	// ---------------------------------------------------------------------------------------------

	bool Scene::CaptureOwn(RayTracingRT::Backend& a_backend, RE::BSTriShape* a_shape, const RayTracingSceneTable::Answer& a_answer, const RayTracingSceneTable::Kind& a_kind,
		RayTracingRT::InstanceCategory a_category, const RE::TESObjectREFR* a_ref, const RE::NiAVObject* a_root, bool a_allowNewMeshes, ObjectShape& o_shape,
		RayTracingSceneTable::Why& o_why)
	{
		using RayTracingSceneTable::Why;
		auto cls = a_answer.cls;
		auto also = a_answer.also;
		if (a_answer.Cutout()) {
			// (45h) Traced with its cut-out; if that is not possible the table answers for it without one.
			// (S1.1b; review SF2: the filter reads the accept decision's value) (S1.2 review S3) the record first; (S6) the reference and root
			captureWhy_ = Why::CutoutRecord;
			auto record = NewRecord(RayTracingShapeClass::Kind::AlphaObject, a_category, a_answer.plant, a_ref, a_root);
			if (CaptureAlphaShape(a_backend, a_shape, a_allowNewMeshes, record, o_shape)) {
				AddRecord(a_shape, std::move(record));
				o_shape.foliage = a_answer.plant;
				o_shape.also = a_answer.also;
				o_shape.root = a_root;
				RayTracingSceneTable::TheRoll().Hold(a_shape, cls, Why::Building);
				return true;
			}
			o_why = captureWhy_;
			const auto solid = Judge(a_shape, a_kind, TableState(false));
			if (!solid.Traced()) {
				if (solid.why == Why::KindOff)
					o_why = solid.why;
				return false;
			}
			cls = solid.cls;
			also = solid.also;
		}
		auto* data = a_shape->GetGeometryRuntimeData().rendererData;
		const auto& counts = a_shape->GetTrishapeRuntimeData();
		const MeshKey key{ data, counts.vertexCount, counts.triangleCount };
		// (S1.1a) The shared BLAS (made when the mesh is seen for the first time): SceneCore::CaptureOpaqueMesh.
		RayTracingSceneCore::MeshReader reader;
		reader.read = [&](RawMesh& o_mesh) { return ReadMesh(a_shape, false, o_mesh); };
		reader.place = [&](const RawMesh& a_mesh, std::vector<float>& o_local) {
			return PlaceVertices(a_shape, a_mesh.vertexBytes.data(), a_mesh.vertexCount, a_mesh.stride, a_mesh.positionOffset, a_mesh.fullPrecision, 0.0, 0.0, o_local, true);
		};
		const RayTracingSceneCore::CaptureConfig captureConfig{ config_.materials, config_.vertexColors, config_.treeVertexColors, config_.leafCopy, config_.vertexNormals };
		const RayTracingSceneCore::ColorFacts colors = config_.vertexColors ? ReadColorFacts(a_shape) : RayTracingSceneCore::ColorFacts{};
		RayTracingSceneCore::MeshShareMap::iterator it;
		captureWhy_ = a_allowNewMeshes || meshes_.contains(key) ? Why::BadData : Why::Budget;
		if (!RayTracingSceneCore::CaptureOpaqueMesh(a_backend, meshes_, captureConfig, stats_.objects.meshTriangles, stats_.objects.overBudget, key, a_allowNewMeshes, reader,
				colors, it)) {
			o_why = captureWhy_;
			return false;
		}
		o_shape = ObjectShape{};
		o_shape.geometry = RE::NiPointer<RE::BSGeometry>(a_shape);
		o_shape.also = also;
		o_shape.root = a_root;
		o_shape.key = key;
		o_shape.blas = it->second.blas;
		o_shape.twoSided = IsTwoSided(a_shape);  // (46g)
		auto record = NewRecord(RayTracingShapeClass::Kind::Object, a_category, false, a_ref, a_root);  // (S1.1b) (S1.2 review S3 / S6)
		o_shape.material = AcquireShapeMaterial(a_backend, a_shape, record);                            // (48f) (S1.2) the row of the record's kind
		MarkWindCandidate(o_shape, a_shape);                                                            // (47l) swaying branches
		AddRecord(a_shape, std::move(record));
		RayTracingSceneTable::TheRoll().Hold(a_shape, cls, Why::Building);
		return true;
	}

	void Scene::CaptureObjectRef(RayTracingRT::Backend& a_backend, const RE::NiPointer<RE::TESObjectREFR>& a_ref, RE::NiAVObject* a_root,
		ObjectKind a_kind, bool a_movedStatic, bool a_allowNewMeshes)
	{
		auto entry = std::make_unique<ObjectRef>();
		entry->ref = a_ref;
		entry->root = a_root;
		entry->kind = a_kind;
		entry->tableKind = { a_kind == ObjectKind::Tree ? Follow::Plant : Follow::Movable, a_movedStatic };
		entry->isStatic = a_movedStatic;
		CaptureShapes(a_backend, *entry, a_allowNewMeshes);
		++stats_.objects.refs[static_cast<int>(a_kind)];
		objectIndex_[a_ref.get()] = entry.get();
		objects_.push_back(std::move(entry));
	}

	void Scene::CaptureShapes(RayTracingRT::Backend& a_backend, ObjectRef& a_object, bool a_allowNewMeshes)
	{
		auto had = std::move(a_object.shapes);
		a_object.shapes.clear();
		Forget(a_object.left);
		a_object.hidden.clear();
		a_object.starved = a_object.skinned = false;
		auto* const root = const_cast<RE::NiAVObject*>(a_object.root);
		const auto& kind = a_object.tableKind;
		const auto category = a_object.kind == ObjectKind::Item ? RayTracingRT::kCategoryItem :
		                      (a_object.kind == ObjectKind::Tree ? RayTracingRT::kCategoryTree : RayTracingRT::kCategoryMovable);
		RayTracingSceneWalk::Walk(root, false, [&](const RayTracingSceneWalk::Met& a_met) {
			using RayTracingSceneTable::Why;
			if (const auto it = std::find_if(had.begin(), had.end(), [&](const ObjectShape& a_shape) { return a_shape.geometry.get() == a_met.geometry; }); it != had.end()) {
				a_object.shapes.push_back(std::move(*it));  // it goes on as it was: Settle says whether the game draws it
				had.erase(it);
				return true;
			}
			const auto answer = Meet(a_met, kind, a_object.left, a_object.hidden, root, a_object.ref.get());
			a_object.skinned = a_object.skinned || OnSkinPath(answer);
			if (!answer.Traced() || OnSkinPath(answer))
				return true;
			auto why = Why::GeometryUnread;
			ObjectShape own;
			if (auto* shape = a_met.geometry->AsTriShape(); shape && CaptureOwn(a_backend, shape, answer, kind, category, a_object.ref.get(), root, a_allowNewMeshes, own, why)) {
				own.yields = a_object.isStatic;
				a_object.shapes.push_back(std::move(own));
				++stats_.objects.shapes;
				return true;
			}
			a_object.starved = a_object.starved || why == Why::Budget;
			Leave(a_object.left, a_met.geometry, answer.cls, why == Why::None ? Why::BadData : why);
			return true;
		});
		for (auto& shape : had)  // no longer in its 3D
			ReleaseShape(a_backend, shape);
	}

	void Scene::ReleaseObject(RayTracingRT::Backend& a_backend, ObjectRef& a_object)
	{
		for (auto& shape : a_object.shapes)
			ReleaseShape(a_backend, shape);
		a_object.shapes.clear();
		Forget(a_object.left);
		a_object.hidden.clear();
		if (a_object.ref)
			refGrave_.push_back(std::move(a_object.ref));
	}

	namespace
	{
		std::mutex g_loadedMutex;
		auto& g_loaded = *new std::vector<RE::NiPointer<RE::TESObjectREFR>>();  // never destroyed: at process exit the game's objects are not released
		std::atomic<bool> g_loadedWanted{ false };
	}

	void Scene::NoteLoaded(RE::TESObjectREFR* a_ref)
	{
		if (!a_ref || !g_loadedWanted.load(std::memory_order_relaxed))
			return;
		std::scoped_lock lock(g_loadedMutex);
		if (g_loaded.size() < 16384)  // past it the check in TakeCellRefs finds them
			g_loaded.emplace_back(a_ref);
	}

	void Scene::TakeLoaded(std::deque<RE::NiPointer<RE::TESObjectREFR>>& io_refs)
	{
		g_loadedWanted.store(!cells_.empty(), std::memory_order_relaxed);
		std::scoped_lock lock(g_loadedMutex);
		std::move(g_loaded.begin(), g_loaded.end(), std::back_inserter(io_refs));
		g_loaded.clear();
	}

	bool Scene::Unhidden(const std::vector<HiddenNode>& a_hidden, std::vector<std::pair<const RE::TESObjectREFR*, const RE::NiAVObject*>>* o_shown)
	{
		bool any = false;
		RayTracingSceneWalk::Drawn drawn;
		for (const auto& entry : a_hidden) {
			if (drawn.Ask(entry.node.get(), entry.root) == RayTracingSceneTable::Why::Hidden)
				continue;
			any = true;
			if (o_shown)
				o_shown->emplace_back(entry.ref, entry.root);
		}
		return any;
	}

	bool Scene::CaptureRef(RayTracingRT::Backend& a_backend, const RE::NiPointer<RE::TESObjectREFR>& a_ref, bool a_allowNewMeshes)
	{
		auto* ref = a_ref.get();
		if (!ref || objectIndex_.contains(ref) || ref->IsDisabled() || ref->IsDeleted())
			return false;
		auto* root = ref->Get3D();
		const Follow follow = FollowOf(ref);
		if (root && follow == Follow::Actor)
			actorRefs_.insert_or_assign(ref, a_ref);  // Characters' (LoadedActors)
		if (!root || follow == Follow::Actor)
			return false;
		const auto* cell = CapturedCellOf(ref);
		if (!cell || cell->gathering)
			return false;  // the cell's own list has it when the cell completes
		if (follow == Follow::Baked) {
			// With instances of its own (ownStatics_ has this 3D), or in the live cell. A capture still under way counts for nothing.
			const auto known = ownStatics_.find(ref);
			const auto tracked = trackedRefs_.find(ref);
			if (!(known != ownStatics_.end() && known->second.root == root) && tracked != trackedRefs_.end() && tracked->second.root == root && tracked->second.baked)
				return false;
			auto& own = ownStatics_[ref];
			if (own.root != root)  // new to the scene: late, and its cell's next capture takes it (unless its parts move)
				own = { root, !PartsMove(root) };
			if (own.late)
				merge_[cell->cell].lastArrival = currentFrame_;
		}
		const std::int64_t captureStart = Qpc();
		CaptureObjectRef(a_backend, a_ref, root, ToObjectKind(follow), follow == Follow::Baked, a_allowNewMeshes);
		times_.objectCapture += static_cast<float>(static_cast<double>(Qpc() - captureStart) * QpcMs());
		++times_.objectsCaptured;
		auto* parent = ref->GetParentCell();
		if (!parent || std::none_of(cells_.begin(), cells_.end(), [&](const std::unique_ptr<Cell>& a_cell) { return a_cell->cell == parent; }))
			++stats_.persistentObjects;
		return true;
	}

	bool Scene::Built(const RayTracingRT::Backend& a_backend, const Cell& a_cell)
	{
		return !a_cell.gathering && std::all_of(a_cell.blas.begin(), a_cell.blas.end(), [&](auto a_handle) { return a_backend.IsBlasBuilt(a_handle); });
	}

	bool Scene::ShapeReady(const RayTracingRT::Backend& a_backend, const ObjectShape& a_shape)
	{
		return a_shape.ready || (a_backend.IsBlasBuilt(a_shape.blas) && (!a_shape.alpha || a_backend.IsAlphaTextureReady(a_shape.texture)));
	}

	void Scene::Settle(const RayTracingRT::Backend& a_backend, ObjectShape& a_shape, RayTracingSceneTable::Why a_away)
	{
		using RayTracingSceneTable::Why;
		a_shape.ready = ShapeReady(a_backend, a_shape);
		if (a_away == Why::None && a_shape.yields && RayTracingSceneTable::TheRoll().Tracing(a_shape.geometry.get()) > (a_shape.registered ? 1u : 0u))
			a_away = Why::HeldBack;  // a live cell stands for it (the cells are settled first)
		if (a_shape.ready && !a_shape.shown && !hold_)
			a_shape.shown = true;  // (46g) else at HandOff
		a_shape.away = a_away;     // not drawn by the game now: no instance
		RayTracingSceneTable::Keep(RayTracingSceneTable::TheRoll(), a_shape.geometry.get(), a_shape.also, a_away,
			a_shape.shown ? Why::None : a_shape.ready ? Why::HeldBack : Why::Building, a_shape.registered);
	}

	void Scene::SettleAll(const RayTracingRT::Backend& a_backend, const std::vector<ObjectShape*>& a_shapes)
	{
		static thread_local std::vector<RayTracingSceneTable::Why> away;
		away.resize(a_shapes.size());
		const std::int64_t start = Qpc();
		RayTracingSceneWalk::AskDrawn(
			a_shapes.size(), [&](std::size_t i) { return std::pair<const RE::NiAVObject*, const RE::NiAVObject*>(a_shapes[i]->geometry.get(), a_shapes[i]->root); },
			[&](std::size_t i, RayTracingSceneTable::Why a_why) { away[i] = a_why; });
		times_.drawn += static_cast<float>(static_cast<double>(Qpc() - start) * QpcMs());
		for (std::size_t i = 0; i < a_shapes.size(); ++i)
			Settle(a_backend, *a_shapes[i], away[i]);
	}

	void Scene::ComesAndGoes(const RE::TESObjectREFR* a_ref, const RE::NiAVObject* a_root)
	{
		if (a_ref->Get3D() != a_root)
			return;
		auto& own = ownStatics_[a_ref];
		if (own.root == a_root && !own.late)
			return;  // known
		own = { a_root };
		loaded_.push_front(RE::NiPointer<RE::TESObjectREFR>(const_cast<RE::TESObjectREFR*>(a_ref)));
	}

	void Scene::SettleBaked(Cell& a_cell, bool a_traced)
	{
		using RayTracingSceneTable::Why;
		const std::int64_t start = Qpc();
		const auto also = RayTracingSceneTable::AlsoOf({ Follow::Baked }, false, false);
		auto& roll = RayTracingSceneTable::TheRoll();
		const auto rootOf = [&](std::size_t g) { return a_cell.geometryOwner[g] < a_cell.tracked.size() ? a_cell.tracked[a_cell.geometryOwner[g]].root : nullptr; };
		RayTracingSceneWalk::AskDrawn(
			a_cell.geometries.size(), [&](std::size_t g) { return std::pair<const RE::NiAVObject*, const RE::NiAVObject*>(a_cell.geometries[g].get(), rootOf(g)); },
			[&](std::size_t g, Why a_why) {
				if (a_cell.geometryOwner[g] >= a_cell.tracked.size())
					a_why = Why::None;  // the landscape: no reference to ask under
				if (a_why != Why::None) {
					a_why = a_traced ? Why::HiddenInChunk : a_why;
					const auto& owner = a_cell.tracked[a_cell.geometryOwner[g]];
					ComesAndGoes(owner.ref.get(), owner.root);
					a_cell.dirty = true;
				}
				bool traced = a_cell.geometryTraced[g] != 0;
				RayTracingSceneTable::Keep(roll, a_cell.geometries[g].get(), also, a_why, a_traced ? Why::None : hold_ ? Why::HeldBack : Why::Building, traced);
				a_cell.geometryTraced[g] = traced ? 1 : 0;
			});
		times_.drawn += static_cast<float>(static_cast<double>(Qpc() - start) * QpcMs());
	}

	void Scene::Track(Cell& a_cell)
	{
		a_cell.live = true;
		for (const auto& tracked : a_cell.tracked) {
			auto& entry = trackedRefs_[tracked.ref.get()];
			++entry.count;
			entry.root = tracked.root;
			entry.baked = tracked.baked;
		}
	}

	bool Scene::Relievable(const RayTracingRT::Backend& a_backend, const Cell& a_live, const Cell& a_next) const
	{
		if (hold_ || !Built(a_backend, a_next))
			return false;  // (a held hand-off: what is on the stage stays, nothing else enters it)
		ankerl::unordered_dense::map<const RE::BSGeometry*, const ObjectShape*> heirs;  // null: in its chunks
		for (const auto& geometry : a_next.geometries)
			heirs.emplace(geometry.get(), nullptr);
		for (const auto& shape : a_next.ownShapes)
			heirs.insert_or_assign(shape.geometry.get(), &shape);
		const auto ready = [&](const ObjectShape* a_heir, const ObjectShape* a_now) {
			return !a_heir || (ShapeReady(a_backend, *a_heir) && (!a_now || !a_now->windReady || (a_heir->windBlas != RayTracingRT::kInvalidBlas && a_backend.IsBlasBuilt(a_heir->windBlas))));
		};
		for (const auto& object : objects_) {
			for (const auto& shape : object->shapes) {
				if (!shape.yields)
					continue;
				const auto [heir, own] = heirs.try_emplace(shape.geometry.get(), &shape);  // not in the new capture: it stands for itself
				if (!own && !ready(heir->second, &shape))
					return false;  // (it would step back for one that is not at this frame's sway yet)
			}
		}
		const auto served = [&](const RE::BSGeometry* a_geometry, const ObjectShape* a_now) {
			const auto heir = heirs.find(a_geometry);
			return heir != heirs.end() && ready(heir->second, a_now);
		};
		ankerl::unordered_dense::set<const RE::NiAVObject*> gone;  // 3D its reference does not have any more (nobody asks that of a shape): it needs no heir
		for (const auto& tracked : a_live.tracked)
			if (tracked.root && (tracked.ref->IsDisabled() || tracked.ref->IsDeleted() || tracked.ref->Get3D() != tracked.root))
				gone.insert(tracked.root);
		const auto rootOf = [&](std::size_t g) { return a_live.geometryOwner[g] < a_live.tracked.size() ? a_live.tracked[a_live.geometryOwner[g]].root : nullptr; };
		for (std::size_t g = 0; g < a_live.geometries.size(); ++g)
			if (a_live.geometryTraced[g] && !gone.contains(rootOf(g)) && !served(a_live.geometries[g].get(), nullptr))
				return false;
		return std::all_of(a_live.ownShapes.begin(), a_live.ownShapes.end(),
			[&](const ObjectShape& a_shape) { return !a_shape.registered || gone.contains(a_shape.root) || served(a_shape.geometry.get(), &a_shape); });
	}

	void Scene::LeaveStage(Cell& a_cell)
	{
		using RayTracingSceneTable::Why;
		auto& roll = RayTracingSceneTable::TheRoll();
		for (std::size_t g = 0; g < a_cell.geometries.size(); ++g)
			if (std::exchange(a_cell.geometryTraced[g], std::uint8_t{ 0 }))
				roll.Untrace(a_cell.geometries[g].get(), Why::HeldBack);
		for (auto& shape : a_cell.ownShapes) {
			if (std::exchange(shape.registered, false))
				roll.Untrace(shape.geometry.get(), Why::HeldBack);
			shape.shown = false;
		}
		a_cell.shown = a_cell.filterRegistered = false;
	}

	void Scene::SettleCell(const RayTracingRT::Backend& a_backend, Cell& a_cell)
	{
		const bool built = Built(a_backend, a_cell);
		if (built && !a_cell.shown && !hold_)
			a_cell.shown = true;  // (46g) else at HandOff
		a_cell.filterRegistered = a_cell.filterRegistered || (built && a_cell.shown);
		if (!a_cell.gathering)
			SettleBaked(a_cell, a_cell.filterRegistered);
		// (45h) The cell's alpha shapes, each once its BLAS and texture are ready (then traced).
		settling_.clear();
		for (auto& shape : a_cell.ownShapes)
			settling_.push_back(&shape);
		SettleAll(a_backend, settling_);
	}

	void Scene::Relieve(const RayTracingRT::Backend& a_backend)
	{
		std::erase_if(next_, [&](std::unique_ptr<Cell>& a_next) {
			const auto live = std::find_if(cells_.begin(), cells_.end(), [&](const auto& a_cell) { return a_cell->cell == a_next->cell; });
			for (auto& shape : a_next->ownShapes)
				shape.ready = ShapeReady(a_backend, shape);  // (UpdateWind goes by it)
			if (!hold_ && Built(a_backend, *a_next))
				SettleCell(a_backend, **live);  // what it stands for in this frame, not in the last one
			if (!Relievable(a_backend, **live, *a_next)) {
				if (hold_ || a_next->gathering || currentFrame_ - a_next->completedFrame < RayTracingStaticMerge::kReadyFrames)
					return false;
				GiveUp(std::move(a_next), "something the old one stands for is not ready in it");
				return true;
			}
			if (const auto it = merge_.find(a_next->cell); it != merge_.end() && std::exchange(it->second.merging, false)) {
				++it->second.merges;
				++stats_.staticMerges;
			}
			LeaveStage(**live);
			// The land does not change with the statics: its BLAS goes on.
			std::swap(a_next->terrainBlas, (*live)->terrainBlas);
			std::swap(a_next->terrainLeft, (*live)->terrainLeft);
			std::swap(a_next->terrainMaterials, (*live)->terrainMaterials);
			std::swap(a_next->terrainSignature, (*live)->terrainSignature);
			std::swap(a_next->terrainTriangles, (*live)->terrainTriangles);
			std::swap(a_next->terrainTried, (*live)->terrainTried);
			Track(*a_next);
			retiring_.push_back(std::move(*live));
			*live = std::move(a_next);
			return true;
		});
	}

	void Scene::GiveUp(std::unique_ptr<Cell> a_next, const char* a_why)
	{
		const auto live = std::find_if(cells_.begin(), cells_.end(), [&](const auto& a_cell) { return a_cell->cell == a_next->cell; });
		if (live != cells_.end()) {
			(*live)->replacing = false;  // (what made it dirty is found again: a baked reference's change by the sample of references, late statics by Due)
			++(*live)->givenUp;
			(*live)->lastTry = currentFrame_;
		}
		if (const auto it = merge_.find(a_next->cell); it != merge_.end())
			it->second.merging = false;
		if (++stats_.anewGivenUp <= 16)
			logger::info("[RayTracing] Cell {:08X}: its capture anew is given up ({}); the one there is stays, tried again later", a_next->formID, a_why);
		retiring_.push_back(std::move(a_next));  // (it was never on the stage: only released)
	}

	void Scene::CountStatics()
	{
		for (auto& [cell, state] : merge_)
			state.late = state.apart = 0;
		for (const auto& object : objects_) {
			if (!object->isStatic)
				continue;
			const auto* cell = CapturedCellOf(object->ref.get());
			if (!cell)
				continue;
			auto& state = merge_[cell->cell];
			++state.apart;
			const auto own = ownStatics_.find(object->ref.get());
			state.late += own != ownStatics_.end() && own->second.late ? 1u : 0u;
		}
		stats_.staticsBaked = stats_.staticsApart = stats_.staticsWaiting = stats_.staticsStaying = stats_.staticsForGood = 0;
		stats_.cellsApart = stats_.cellsEmpty = 0;
		for (const auto& cell : cells_) {
			if (cell->gathering)
				continue;
			stats_.staticsBaked += cell->bakedRefs;
			const auto it = merge_.find(cell->cell);
			if (it == merge_.end())
				continue;
			auto& state = it->second;
			stats_.staticsApart += state.apart;
			stats_.staticsWaiting += state.Waiting();
			stats_.staticsStaying += state.late - state.Waiting();
			stats_.staticsForGood += state.apart - state.late;
			stats_.cellsEmpty += cell->bakedRefs == 0 && state.apart > 0 ? 1u : 0u;
			if (!state.StaysApart(currentFrame_, cell->completedFrame, cell->bakedRefs))
				continue;
			++stats_.cellsApart;
			if (!state.told)
				logger::warn("[RayTracing] Cell {:08X}: {} statics have ray-traced instances of their own and {} are in its chunks, {} frames after its capture ({} still to be merged, "
							 "{} came after the last of {} merges and stay, {} come and go or have moving parts): slower than it should be",
					cell->formID, state.apart, cell->bakedRefs, currentFrame_ - cell->completedFrame, state.Waiting(), state.late - state.Waiting(), RayTracingStaticMerge::kMaxMerges,
					state.apart - state.late);
			state.told = true;
		}
	}

	bool Scene::TakeArrivals(RayTracingRT::Backend& a_backend, std::int64_t a_deadline, bool a_allowNewMeshes)
	{
		bool any = false;
		// 1. Every captured object, every frame: still enabled, same 3D, still in a captured cell?
		//    Otherwise it retires (traced this frame, released in EndFrame); a changed one is
		//    captured again below (its new 3D is a load event).
		{
			std::vector<std::unique_ptr<ObjectRef>> keep;
			keep.reserve(objects_.size());
			for (auto& object : objects_) {
				auto* ref = object->ref.get();
				// (45f) Persistent references (doors, ...) belong to the worldspace's persistent
				// cell: they are in the scene while the cell of their square is captured.
				const bool inScene = CapturedCellOf(ref) != nullptr;
				bool valid = inScene && !ref->IsDisabled() && !ref->IsDeleted() && ref->Get3D() == object->root;
				const auto own = object->isStatic ? ownStatics_.find(ref) : ownStatics_.end();
				if (object->isStatic)
					valid = valid && own != ownStatics_.end() && own->second.root == object->root;
				if (!valid) {
					objectIndex_.erase(ref);
					retiringObjects_.push_back(std::move(object));
					continue;
				}
				// A part hidden at the capture that shows now is taken now; so is one the memory budget left out, while there is room again and time.
				const bool shows = Unhidden(object->hidden);
				if (shows && object->isStatic)
					own->second.late = false;  // it comes and goes: instances of its own for good
				if (shows || (object->starved && a_allowNewMeshes && Qpc() < a_deadline)) {
					CaptureShapes(a_backend, *object, a_allowNewMeshes);
					any = true;
				}
				keep.push_back(std::move(object));
			}
			objects_ = std::move(keep);
		}

		// 2. The references whose 3D the game set since the last update (NoteLoaded: every 3D goes through that call).
		TakeLoaded(loaded_);
		std::erase_if(actorRefs_, [](const auto& a_entry) { return !a_entry.second->Get3D() || a_entry.second->IsDeleted(); });
		for (std::uint32_t taken = 0; !loaded_.empty() && (taken == 0 || Qpc() < a_deadline); ++taken) {
			const auto ref = std::move(loaded_.front());
			loaded_.pop_front();
			any = CaptureRef(a_backend, ref, a_allowNewMeshes) || any;
		}
		return any;
	}

	bool Scene::TakeCellRefs(RayTracingRT::Backend& a_backend, std::int64_t a_deadline, bool a_allowNewMeshes)
	{
		const bool any = !cellRefs_.empty();
		// The references of cells that completed (the cell's own list, read when it completed: whatever was loaded before or while it was captured).
		while (!cellRefs_.empty() && Qpc() < a_deadline) {
			const auto ref = std::move(cellRefs_.front());
			cellRefs_.pop_front();
			CaptureRef(a_backend, ref, a_allowNewMeshes);
		}
		return any;
	}

	void Scene::CheckRefs(RayTracingRT::Backend& a_backend, std::int64_t a_deadline, bool a_allowNewMeshes)
	{
		// The check: a slice of the captured cells' references per frame; one it finds missing is taken and counted (expected 0).
		if (cellRefs_.empty() && !cells_.empty()) {
			constexpr std::size_t kCheckPerFrame = 128;
			if (checkCursor_ >= checkList_.size()) {
				checkList_.clear();
				checkCursor_ = 0;
				const auto& cell = cells_[checkCell_++ % cells_.size()];
				if (!cell->gathering)
					CollectCellRefs(cell->cell, cell->x, cell->y, checkList_, nullptr);
			}
			for (std::size_t n = 0; n < kCheckPerFrame && checkCursor_ < checkList_.size() && Qpc() < a_deadline; ++n) {
				const auto ref = std::move(checkList_[checkCursor_++]);
				if (CaptureRef(a_backend, ref, a_allowNewMeshes)) {
					if (++stats_.objects.foundByCheck <= 16)
						logger::info("[RayTracing] Scene check: {:08X} was in a captured cell and not in the scene; taken now", ref->GetFormID());
				}
			}
		}
	}

	Scene::Cell* Scene::NearestToCapture() const
	{
		RE::NiPoint3 eye{};
		auto* eyePlayer = transition_ ? RE::PlayerCharacter::GetSingleton() : nullptr;
		if (eyePlayer)
			eye = eyePlayer->GetPosition();  // (46k) behind the loading screen the camera is still at the place left
		else if (const auto worldCamera = UpscalingCamera::GetWorldCamera(); worldCamera.rootCamera)  // (54o) the world camera (off: the root node, as before)
			eye = worldCamera.rootPosition;
		Cell* nearest = nullptr;
		float best = FLT_MAX;
		for (const auto& cell : cells_) {
			// (46g) While a transition holds the hand-off the destination is loaded already: a short settle.
			if (!cell->gathering || currentFrame_ - cell->seenFrame < (hold_ ? 3u : kSettleFrames))
				continue;
			const float dx = (static_cast<float>(cell->x) + 0.5f) * kCellUnits - eye.x;
			const float dy = (static_cast<float>(cell->y) + 0.5f) * kCellUnits - eye.y;
			const float d = dx * dx + dy * dy;
			if (d < best) {
				best = d;
				nearest = cell.get();
			}
		}
		return nearest;
	}

	void Scene::Capture(RayTracingRT::Backend& a_backend, float a_budgetMs, std::int64_t a_deadline)
	{
		// The order, and what each has: one budget (a_deadline) for all of them, in turn.
		//   1. arrivals: what became of the captured objects, parts that show, references whose 3D the game set (one a frame at least)
		//   2. cells captured for the first time, nearest first
		//   3. the objects of the cells that completed, then the check
		//   4. cells captured anew: only while nothing of 1 to 3 waits, here or in the backend's queue of builds; what is left of the budget. They wait else.
		const bool allowNew = a_budgetMs > 0.0f;
		std::int64_t at = Qpc();
		const auto lap = [&]() {
			const std::int64_t now = Qpc();
			return static_cast<float>(static_cast<double>(now - std::exchange(at, now)) * QpcMs());
		};
		// (S1.4a C3, fix SF2) The sub-lap sessions span rt_gather (2 and 4): read + proc + commit = rt_gather.
		RayTracingRT::Laps::State gatherLaps;

		bool busy = TakeArrivals(a_backend, a_deadline, allowNew);
		times_.objects += lap();
		{
			RayTracingRT::Laps::Session session(gatherLaps);
			while (Qpc() < a_deadline) {
				auto* cell = NearestToCapture();
				if (!cell)
					break;
				busy = true;
				if (!Gather(a_backend, *cell, a_deadline))
					break;
			}
		}
		times_.gather += lap();
		busy = TakeCellRefs(a_backend, a_deadline, allowNew) || busy;
		CheckRefs(a_backend, a_deadline, allowNew);
		times_.objects += lap();
		if (!next_.empty() && loaded_.empty() && cellRefs_.empty() && !NearestToCapture() && a_backend.QueuedBuilds() == 0) {
			// (nothing of 1 to 3 at all in this frame: a quarter of the budget at least, whatever the walk over the scene took of it)
			const std::int64_t deadline = busy ? a_deadline : std::max(a_deadline, Qpc() + static_cast<std::int64_t>(static_cast<double>(a_budgetMs) * 0.25 / QpcMs()));
			RayTracingRT::Laps::Session session(gatherLaps);
			for (auto& cell : next_)
				if (cell->gathering && (Qpc() >= deadline || !Gather(a_backend, *cell, deadline)))
					break;
		}
		times_.gather += lap();
		times_.gatherRead = RayTracingRT::Laps::Ms(gatherLaps, RayTracingRT::Laps::Read);
		times_.gatherProcess = RayTracingRT::Laps::Ms(gatherLaps, RayTracingRT::Laps::Process);
		times_.gatherCommit = RayTracingRT::Laps::Ms(gatherLaps, RayTracingRT::Laps::Commit);
	}

	void Scene::SettleObjects(const RayTracingRT::Backend& a_backend)
	{
		// Traced once a shape's BLAS is built (it is then in this
		//    frame's TLAS and in every one until EndFrame releases it).
		//    (45h) An alpha shape also waits for its texture (the 256x256 copy is made on D3D11 first).
		stats_.objects.registeredShapes = 0;
		settling_.clear();
		for (auto& object : objects_)
			for (auto& shape : object->shapes)
				settling_.push_back(&shape);
		SettleAll(a_backend, settling_);
		for (const auto* shape : settling_)
			stats_.objects.registeredShapes += shape->registered ? 1u : 0u;
		// Late statics whose cell stands for them now. (One the game hid a part of since comes and goes: for good.)
		std::erase_if(objects_, [&](std::unique_ptr<ObjectRef>& a_object) {
			using RayTracingSceneTable::Why;
			const auto own = a_object->isStatic ? ownStatics_.find(a_object->ref.get()) : ownStatics_.end();
			if (own == ownStatics_.end() || !own->second.late)
				return false;
			bool served = true;
			for (const auto& shape : a_object->shapes) {
				own->second.late = own->second.late && (shape.away == Why::None || shape.away == Why::HeldBack);
				served = served && shape.away == Why::HeldBack;
			}
			const auto tracked = trackedRefs_.find(a_object->ref.get());
			if (!own->second.late || !served || hold_ || tracked == trackedRefs_.end() || !tracked->second.baked || tracked->second.root != a_object->root)
				return false;
			ownStatics_.erase(own);
			objectIndex_.erase(a_object->ref.get());
			leaving_.push_back(std::move(a_object));
			return true;
		});
		std::uint32_t alphaMeshes = 0;
		for (const auto& [key, mesh] : meshes_)
			alphaMeshes += key.kind != 0 ? 1 : 0;
		stats_.objects.meshes = static_cast<std::uint32_t>(meshes_.size()) - alphaMeshes;
		stats_.alpha.meshes = alphaMeshes;
		stats_.objects.captured = static_cast<std::uint32_t>(objects_.size());
	}

	void Scene::ReleaseLeaving(RayTracingRT::Backend& a_backend, double a_budgetMs)
	{
		const std::int64_t deadline = Qpc() + static_cast<std::int64_t>(a_budgetMs / std::max(QpcMs(), 1e-9));
		for (std::size_t released = 0; !leaving_.empty() && (released < 4 || Qpc() < deadline); ++released) {
			ReleaseObject(a_backend, *leaving_.back());
			leaving_.pop_back();
		}
	}

	void Scene::AppendObjectInstances(const std::vector<std::unique_ptr<ObjectRef>>& a_objects, std::vector<RayTracingRT::Instance>& o_instances,
		bool a_expected) const
	{
		for (const auto& object : a_objects) {
			const auto category = object->kind == ObjectKind::Item ? RayTracingRT::kCategoryItem :
			                      (object->kind == ObjectKind::Tree ? RayTracingRT::kCategoryTree : RayTracingRT::kCategoryMovable);
			const std::uint32_t refID = a_expected ? object->ref->GetFormID() : 0;
			for (const auto& shape : object->shapes)
				AppendShapeInstance(shape, category, refID, a_expected, o_instances);
		}
	}

	bool Scene::Gather(RayTracingRT::Backend& a_backend, Cell& a_cell, std::int64_t a_deadline)
	{
		gatherBackend_ = &a_backend;
		gatherInterior_ = a_cell.interior;  // (46c) window masks with their cut-out (TableState)
		const std::int64_t start = Qpc();
		auto& skipped = stats_.skipped;

		if (!a_cell.snapshotTaken) {
			a_cell.snapshotTaken = true;
			CollectCellRefs(a_cell.cell, a_cell.x, a_cell.y, a_cell.pending, &stats_.persistentRefs);
			if constexpr (!kCaptureLandscape)
				a_cell.landDone = true;  // (45f) landscape only receives (kCaptureLandscape)
		}

		while (a_cell.cursor < a_cell.pending.size()) {
			if (Qpc() >= a_deadline)
				break;
			auto& refPtr = a_cell.pending[a_cell.cursor];
			auto* ref = refPtr.get();
			// (45j) A reference whose capture ran out of time last frame resumes at its next shape.
			if (a_cell.shapeSkip > 0) {
				auto* root = ref ? ref->Get3D() : nullptr;
				if (!root || root != a_cell.resumeRoot) {
					// Its 3D changed meanwhile: the tracked entry triggers a recapture of the cell.
					a_cell.shapeSkip = 0;
					a_cell.resumeRoot = nullptr;
					++a_cell.cursor;
					continue;
				}
				if (!CaptureResumable(a_cell, ref, root, a_deadline))
					break;
				++a_cell.cursor;
				continue;
			}
			++a_cell.cursor;
			if (!ref)
				continue;
			switch (FollowOf(ref)) {
			case Follow::Actor:
				++skipped.actors;
				continue;
			case Follow::Baked:
				break;
			default:
				continue;  // (45e) its own instances: taken when the cell completes (TakeCellRefs)
			}
			const bool disabled = ref->IsDisabled() || ref->IsDeleted();
			auto* root = ref->Get3D();
			// Tracked either way: a baked one that changes makes the cell captured anew; one that gets its 3D or is enabled later is a load event.
			a_cell.tracked.push_back(TrackedRef{ refPtr, root, disabled });
			if (a_cell.live) {  // (one being captured anew: Track)
				auto& entry = trackedRefs_[ref];  // (45j) missed-caster index
				++entry.count;
				entry.root = root;
				entry.baked = false;
			}
			if (disabled || !root) {
				++skipped.disabled;
				continue;
			}
			// (45g) A static whose parts move or switch, and one that has instances of its own already: not baked where it stands now.
			const auto own = ownStatics_.find(ref);
			const bool same = own != ownStatics_.end() && own->second.root == root;
			if ((same && !own->second.late) || PartsMove(root)) {
				ownStatics_[ref] = { root };
				++skipped.physicsParts;
				continue;
			}
			if (own != ownStatics_.end() && !same)
				ownStatics_.erase(own);
			// (a late one keeps its own instances until this capture is live and traced: Settle, SettleObjects)
			a_cell.tracked.back().baked = true;
			if (a_cell.live)
				trackedRefs_[ref].baked = true;
			++a_cell.bakedRefs;
			if (!CaptureResumable(a_cell, ref, root, a_deadline)) {
				--a_cell.cursor;  // resumed next frame at the shape that did not fit
				break;
			}
		}

		if (a_cell.cursor >= a_cell.pending.size() && !a_cell.landDone && Qpc() < a_deadline) {
			a_cell.landDone = true;
			a_cell.landSignature = LandSignature(a_cell.cell);
			if (auto* land = a_cell.cell->GetRuntimeData().cellLand; land && land->loadedData) {
				for (auto& quad : land->loadedData->geom) {
					auto* shape = quad.get();
					if (!shape || shape->GetFlags().any(RE::NiAVObject::Flag::kHidden))
						continue;
					AppendShape(a_cell, shape, true);
				}
			}
		}

		a_cell.gatherMs += static_cast<double>(Qpc() - start) * QpcMs();
		if (a_cell.cursor < a_cell.pending.size() || !a_cell.landDone)
			return false;

		RayTracingRT::Laps::Scope closeLap(RayTracingRT::Laps::Process);  // (S1.4a C3) the chunk close (its BLAS creation: Commit)
		CloseChunk(a_backend, a_cell, 0);
		CloseChunk(a_backend, a_cell, 1);  // (46n)
		a_cell.pending.clear();
		a_cell.pending.shrink_to_fit();
		a_cell.gathering = false;
		a_cell.completedFrame = currentFrame_;
		std::sort(a_cell.hidden.begin(), a_cell.hidden.end(), [](const auto& a, const auto& b) { return a.node.get() < b.node.get(); });  // a resumed reference is walked again
		a_cell.hidden.erase(std::unique(a_cell.hidden.begin(), a_cell.hidden.end()), a_cell.hidden.end());
		if (a_cell.live) {  // (while one is captured anew the live one's references are taken as they come)
			std::vector<RE::NiPointer<RE::TESObjectREFR>> refs;
			CollectCellRefs(a_cell.cell, a_cell.x, a_cell.y, refs, nullptr);
			std::move(refs.begin(), refs.end(), std::back_inserter(cellRefs_));
		}
		stats_.lastCellMs = static_cast<float>(a_cell.gatherMs);
		return true;
	}

	void Scene::Update(RayTracingRT::Backend& a_backend, float a_budgetMs, std::uint32_t a_frame, float a_memoryUsed)
	{
		const std::int64_t frameStart = Qpc();
		recordClock_.Frame();  // (S1.1 review SF1)
		times_.objectCapture = 0.0f;
		times_.objectsCaptured = 0;
		times_.recaptures = 0;
		times_.gridDiff = times_.gather = times_.registration = times_.objects = times_.drawn = 0.0f;
		times_.gatherRead = times_.gatherProcess = times_.gatherCommit = 0.0f;  // (S1.4a C3)
		currentFrame_ = a_frame;
		if (flushRequested_.exchange(false)) {
			ReleaseAll(a_backend);
			// (46g) Behind a loading screen the place being left is still attached: not captured again.
			if (transition_) {
				departingPending_ = true;
				departingSkipped_ = 0;
			}
		}

		auto* tes = RE::TES::GetSingleton();
		// (46c) Interiors: the player's interior cell is the one "grid cell" (when Ray Tracing's point lights want it).
		auto* interior = tes ? tes->interiorCell : nullptr;
		// (46d) Behind a door's loading screen the player is already in the interior while TES still lists the old
		// exterior grid: the interior is taken from the player then (captured once loaded), the exterior is not
		// captured again for nothing (46c spent the loading screen re-capturing the street it was leaving).
		if (!interior) {
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* parent = player ? player->GetParentCell() : nullptr;
			if (parent && parent->IsInteriorCell())
				interior = parent;
		}
		const bool interiorWanted = interior && interiorEnabled_;
		if (!tes || (interior && !interiorWanted) ||
			(!interior && (!tes->gridCells || tes->gridCells->length == 0 || tes->gridCells->length > 63))) {
			if (!cells_.empty() || !objects_.empty())
				ReleaseAll(a_backend);
			stats_.lastGatherMs = 0.0f;
			times_.update = 0.0f;
			return;
		}

		// 1. Grid diff: cells that left the grid (or are no longer the same attached cell) go now.
		std::vector<RE::TESObjectCELL*> attached;
		std::uint32_t notAttached = 0;  // (46k)
		if (interiorWanted) {
			if (interior->IsInteriorCell() && InteriorLoaded(interior))
				attached.push_back(interior);
			else if (interior->IsInteriorCell())
				++notAttached;
		} else {
			auto* grid = tes->gridCells;
			attached.reserve(static_cast<std::size_t>(grid->length) * grid->length);
			for (std::uint32_t gx = 0; gx < grid->length; ++gx) {
				for (std::uint32_t gy = 0; gy < grid->length; ++gy) {
					auto* cell = grid->GetCell(gx, gy);
					if (cell && cell->IsExteriorCell() && cell->GetCoordinates()) {
						if (cell->IsAttached())
							attached.push_back(cell);
						else
							++notAttached;
					}
				}
			}
		}
		if (departingPending_) {
			departingPending_ = false;
			departing_.assign(attached.begin(), attached.end());
		}
		// (45e) Retired, not released: still traced this frame (the shadow map may have left their
		// casters out already), released in EndFrame.
		RetireIf([&](const Cell& a_cell) {
			const bool inGrid = std::find(attached.begin(), attached.end(), a_cell.cell) != attached.end();
			return !(inGrid && Validate(a_cell));
		});
		std::erase_if(merge_, [&](const auto& a_entry) { return std::find(attached.begin(), attached.end(), a_entry.first) == attached.end(); });
		std::erase_if(next_, [&](std::unique_ptr<Cell>& a_next) {
			if (std::any_of(cells_.begin(), cells_.end(), [&](const auto& a_cell) { return a_cell->cell == a_next->cell; }))
				return false;
			retiring_.push_back(std::move(a_next));  // its cell is gone (it was never on the stage: only released)
			return true;
		});
		if (a_memoryUsed > RayTracingStaticMerge::kRoomToGoOn)  // what is left is the arrivals'
			for (auto& entry : std::exchange(next_, {}))
				GiveUp(std::move(entry), "memory");

		// 2. Changes inside captured cells (landscape rebuilt, a captured reference got new 3D or
		// was enabled / disabled) mark the cell dirty; a sample of references is checked per frame.
		{
			std::size_t total = 0;
			for (const auto& cell : cells_) {
				total += cell->tracked.size();
				if (LandscapeCaptured() && !cell->gathering && LandSignature(cell->cell) != cell->landSignature)
					cell->dirty = true;
				// A hidden part of one of its statics shows: the static gets instances of its own now, as in SettleBaked. The cell stays as it is; what it
				// has of that static it goes on standing for.
				if (std::vector<std::pair<const RE::TESObjectREFR*, const RE::NiAVObject*>> shown; !cell->gathering && Unhidden(cell->hidden, &shown)) {
					for (const auto& [ref, root] : shown)
						ComesAndGoes(ref, root);
					std::erase_if(cell->hidden, [&](const HiddenNode& a_node) {
						return std::any_of(shown.begin(), shown.end(), [&](const auto& a_shown) { return a_shown.first == a_node.ref; });  // its object has them all
					});
				}
			}
			if (total > 0) {
				validationCursor_ %= total;
				const std::size_t window = std::min(kValidatePerFrame, total);
				std::size_t index = 0;
				for (const auto& cell : cells_) {
					for (const auto& tracked : cell->tracked) {
						const std::size_t g = index++;
						if (cell->gathering || cell->dirty || cell->replacing || (g + total - validationCursor_) % total >= window)
							continue;
						auto* ref = tracked.ref.get();
						const bool disabled = ref->IsDisabled() || ref->IsDeleted();
						if (tracked.baked && (disabled || ref->Get3D() != tracked.root))
							cell->dirty = true;
					}
				}
				validationCursor_ += window;
			}
			const auto mayBegin = [&](const Cell& a_cell) {
				return a_budgetMs > 0.0f && RayTracingStaticMerge::MayBegin(a_frame, a_cell.completedFrame, a_cell.lastTry, a_cell.givenUp, a_memoryUsed);
			};
			// Statics that came after their cell's capture: one capture for all of them once no more come (StaticMerge.h).
			for (const auto& cell : cells_) {
				const auto it = merge_.find(cell->cell);
				if (it == merge_.end() || cell->gathering || cell->dirty || cell->replacing || hold_ || transition_ ||
					!it->second.Due(a_frame, cell->completedFrame) || !mayBegin(*cell))
					continue;  // (behind a loading screen nothing is seen of it: afterwards)
				cell->dirty = true;
				it->second.merging = true;
				logger::info("[RayTracing] Cell {:08X}: {} statics came after its capture ({} in its chunks): captured anew with them ({} of at most {})", cell->formID,
					it->second.late, cell->bakedRefs, it->second.merges + 1, RayTracingStaticMerge::kMaxMerges);
			}
			// Recaptured no more often than MayBegin says, per cell: a cell whose 3D is still
			// streaming in settles first instead of being rebuilt for every object that appears.
			// (45e) The old capture stays live (traced, its casters left out of the shadow map) until
			// the new one relieves it (Relieve). Releasing it at once
			// left a hole -- no ray-traced shadow and, where the filter had already dropped the
			// casters, no shadow at all -- for the settle + capture + build time of the cell.
			for (auto& cell : cells_) {
				if (!cell->dirty || cell->replacing || !mayBegin(*cell))
					continue;
				++stats_.recaptures;
				++times_.recaptures;
				cell->dirty = false;
				cell->replacing = true;
				auto entry = std::make_unique<Cell>();
				entry->cell = cell->cell;
				entry->formID = cell->formID;
				entry->x = cell->x;
				entry->y = cell->y;
				entry->interior = cell->interior;  // (46c)
				entry->waits = true;
				next_.push_back(std::move(entry));  // (its 3D has settled: captured right away)
			}
		}

		// 3. New cells (captured once they have been in the grid for kSettleFrames).
		gateStats_.waiting = gateStats_.unsettled = 0;
		std::uint32_t untracked = 0;
		for (auto* cell : attached) {
			const bool known = std::any_of(cells_.begin(), cells_.end(), [&](const std::unique_ptr<Cell>& a_cell) { return a_cell->cell == cell; });
			if (known)
				continue;
			bool gateOpened = false;
			if (transition_ && loadGate_) {
				// (46k) Behind the loading screen (the loading pump): only cells that finished loading, and only once their 3D is
				// in place; the place being left never fires the event (it does not load again), so it is not captured again.
				const bool loaded = std::find(fullyLoaded_.begin(), fullyLoaded_.end(), cell) != fullyLoaded_.end();
				auto seen = std::find_if(gateSeen_.begin(), gateSeen_.end(), [&](const auto& a_entry) { return a_entry.first == cell; });
				if (seen == gateSeen_.end()) {
					gateSeen_.emplace_back(cell, a_frame);
					seen = std::prev(gateSeen_.end());
				}
				if (!RayTracingArrival::CellMayBeCaptured(loaded, arrived_, a_frame - seen->second)) {
					++gateStats_.waiting;
					++untracked;
					continue;
				}
				if (!TransformsSettled(cell)) {
					++gateStats_.unsettled;
					++gateStats_.unsettledTotal;
					++untracked;
					continue;
				}
				++gateStats_.captured;
				if (loaded)
					++gateStats_.byEvent;
				gateOpened = true;
			} else if (transition_ && std::find(departing_.begin(), departing_.end(), cell) != departing_.end()) {
				++departingSkipped_;
				++untracked;
				continue;
			}
			auto entry = std::make_unique<Cell>();
			entry->live = true;
			entry->cell = cell;
			entry->formID = cell->GetFormID();
			if (cell->IsInteriorCell()) {
				// (46c) Chunk origin: the 4096 square the player stands in (positions stay small floats).
				entry->interior = true;
				RE::NiPoint3 at{};
				if (auto* player = RE::PlayerCharacter::GetSingleton())
					at = player->GetPosition();
				entry->x = std::isfinite(at.x) ? static_cast<std::int32_t>(std::floor(at.x / kCellUnits)) : 0;
				entry->y = std::isfinite(at.y) ? static_cast<std::int32_t>(std::floor(at.y / kCellUnits)) : 0;
				// A shorter settle (an interior arrives behind a loading screen); references whose 3D comes later
				// make the cell dirty and it is captured again (as outdoors).
				entry->seenFrame = a_frame - kSettleFrames + 10;
			} else {
				entry->x = cell->GetCoordinates()->cellX;
				entry->y = cell->GetCoordinates()->cellY;
				entry->seenFrame = a_frame;
			}
			if (gateOpened)
				entry->seenFrame = a_frame - kSettleFrames;  // (46k) loaded and in place: captured right away
			cells_.push_back(std::move(entry));
		}
		stats_.cellsUntracked = untracked;
		stats_.cellsNotAttached = notAttached;

		// 4. - 5. Objects and cells: what is captured in this frame.
		times_.gridDiff = static_cast<float>(static_cast<double>(Qpc() - frameStart) * QpcMs());
		const std::int64_t deadline = frameStart + static_cast<std::int64_t>(static_cast<double>(a_budgetMs) / QpcMs());
		Capture(a_backend, a_budgetMs, deadline);

		const std::int64_t registrationStart = Qpc();
		// 6. Caster filter: a cell's shapes leave the cascades once all its BLASes are built.
		// Registration happens here, before this frame's trace: a registered cell is built, so it is
		// in this frame's TLAS and in every later one until EndFrame releases it.
		cellsReady_ = 0;
		stats_.cellsTracked = 0;
		stats_.cellsComplete = stats_.cellsGathering = 0;
		stats_.shapes = stats_.landQuads = 0;
		stats_.triangles = 0;
		if (!next_.empty())
			Relieve(a_backend);
		for (auto& cell : cells_)
			SettleCell(a_backend, *cell);
		stats_.interior = false;
		stats_.interiorShapes = 0;
		stats_.interiorTriangles = 0;
		stats_.interiorGatherMs = 0.0f;
		for (auto& cell : cells_) {
			if (cell->interior) {
				// (46c)
				stats_.interior = true;
				stats_.interiorShapes += cell->shapes;
				stats_.interiorTriangles += cell->triangles;
				stats_.interiorGatherMs += static_cast<float>(cell->gatherMs);
				if (cell->hasBounds) {
					for (int a = 0; a < 3; ++a) {
						stats_.interiorBounds[a] = static_cast<float>(cell->boundsMin[a]);
						stats_.interiorBounds[3 + a] = static_cast<float>(cell->boundsMax[a]);
					}
				}
			}
			++stats_.cellsTracked;
			stats_.shapes += cell->shapes;
			stats_.landQuads += cell->landQuads;
			stats_.triangles += cell->triangles;
			if (cell->gathering) {
				++stats_.cellsGathering;
				continue;
			}
			++stats_.cellsComplete;
			if (cell->filterRegistered)
				++cellsReady_;
		}

		const std::int64_t objectsStart = Qpc();
		times_.registration = static_cast<float>(static_cast<double>(objectsStart - registrationStart) * QpcMs());
		// 7. (45e) Objects with their own instances (doors, items, trees): which of them are traced.
		SettleObjects(a_backend);
		CountStatics();
		// 7b. (48a) Terrain for RT reflections only (its own BLAS per cell; nothing else changes).
		UpdateTerrain(a_backend, std::max(deadline, Qpc() + static_cast<std::int64_t>(0.25 / std::max(QpcMs(), 1e-9))));
		times_.objects += static_cast<float>(static_cast<double>(Qpc() - objectsStart) * QpcMs());

		// (45h) Alpha shapes held / traced now.
		stats_.alpha.captured = stats_.alpha.registered = 0;
		for (const auto& cell : cells_) {
			for (const auto& shape : cell->ownShapes) {
				++stats_.alpha.captured;
				stats_.alpha.registered += shape.ready ? 1 : 0;
			}
		}
		for (const auto& object : objects_) {
			for (const auto& shape : object->shapes) {
				if (!shape.alpha)
					continue;
				++stats_.alpha.captured;
				stats_.alpha.registered += shape.ready ? 1 : 0;
			}
		}

		// 8. (47l) Foliage sway: the candidates' wind meshes (their own small CPU budget: the capture may have used all of its own).
		{
			const double windMs = (transition_ || hold_) ? 4.0 : 0.5;
			UpdateWind(a_backend, Qpc() + static_cast<std::int64_t>(windMs / std::max(QpcMs(), 1e-9)), a_budgetMs > 0.0f);
		}

		stats_.lastGatherMs = static_cast<float>(static_cast<double>(Qpc() - frameStart) * QpcMs());
		times_.update = stats_.lastGatherMs;
		stats_.maxGatherMs = std::max(stats_.maxGatherMs, stats_.lastGatherMs);
	}

	void Scene::CollectInstances(std::vector<RayTracingRT::Instance>& o_instances, bool a_expected) const
	{
		const std::int64_t start = Qpc();
		o_instances.clear();
		// Retiring captures too: they are traced this frame and released after it.
		for (const auto* list : { &cells_, &retiring_ }) {
			for (const auto& cell : *list) {
				const double x = static_cast<double>(cell->x) * kCellUnits;
				const double y = static_cast<double>(cell->y) * kCellUnits;
				// (46g) A cell's chunks only once the whole cell is handed off (never chunk by chunk).
				for (std::size_t i = 0; cell->shown && i < cell->blas.size(); ++i) {
					// (S1.1a) SceneCore::ChunkInstance. (46g) Two-sided unless known one-sided.
					RayTracingRT::Instance instance = RayTracingSceneCore::ChunkInstance(cell->blas[i], x, y, i >= cell->chunkTwoSided.size() || cell->chunkTwoSided[i] != 0);
					if (a_expected && i < cell->chunkGeometries.size()) {
						// (45f) The box of the live bound spheres of the shapes baked into this chunk.
						for (int a = 0; a < 3; ++a) {
							instance.expectMin[a] = DBL_MAX;
							instance.expectMax[a] = -DBL_MAX;
						}
						for (const std::uint32_t g : cell->chunkGeometries[i]) {
							if (g >= cell->geometries.size())
								continue;
							const auto& b = cell->geometries[g]->worldBound;
							if (!std::isfinite(b.radius) || b.radius <= 0.0f)
								continue;
							const float center[3] = { b.center.x, b.center.y, b.center.z };
							for (int a = 0; a < 3; ++a) {
								instance.expectMin[a] = std::min(instance.expectMin[a], static_cast<double>(center[a]) - b.radius);
								instance.expectMax[a] = std::max(instance.expectMax[a], static_cast<double>(center[a]) + b.radius);
							}
							instance.hasExpected = true;
						}
					}
					o_instances.push_back(instance);
				}
				// (45h) The cell's alpha shapes: an instance each (registered ones only).
				for (const auto& shape : cell->ownShapes)
					AppendShapeInstance(shape, shape.windCandidate ? RayTracingRT::kCategoryTree : RayTracingRT::kCategoryCell, 0, a_expected, o_instances);
				// (48a) Its terrain (RT reflections only; kCategoryTerrain: its own instance mask). Not a caster: no expected box.
				if (terrain_ && cell->shown && cell->terrainBlas != RayTracingRT::kInvalidBlas)
					o_instances.push_back(RayTracingSceneCore::TerrainInstance(cell->terrainBlas, x, y));  // (S1.1a)
			}
		}
		AppendObjectInstances(objects_, o_instances, a_expected);
		AppendObjectInstances(retiringObjects_, o_instances, a_expected);
		times_.instances = static_cast<float>(static_cast<double>(Qpc() - start) * QpcMs());
	}

	void Scene::RefreshPersistent(bool a_force) const
	{
		auto* tes = RE::TES::GetSingleton();
		auto* worldSpace = tes ? tes->GetRuntimeData2().worldSpace : nullptr;
		auto* sky = worldSpace ? worldSpace->GetSkyCell() : nullptr;
		if (!sky) {
			persistent_ = {};
			return;
		}
		auto& data = sky->GetRuntimeData();
		const std::size_t count = data.references.size();
		// Rebuilt when the persistent cell is another one, or its reference list changed (at most
		// every 4 s for the check in TakeCellRefs; a cell capture asks with a_force).
		if (persistent_.sky == sky && persistent_.references == count)
			return;
		if (persistent_.sky == sky && !a_force && currentFrame_ - persistent_.builtFrame < 240)
			return;
		Util::FrameTrace::NoteJob(Util::FrameTrace::Job::RtPersistent);  // (47p)
		persistent_.sky = sky;
		persistent_.references = count;
		persistent_.builtFrame = currentFrame_;
		persistent_.bySquare.clear();
		RE::BSSpinLockGuard lock(data.spinLock);
		for (const auto& ref : data.references) {
			if (!ref)
				continue;
			const auto position = ref->GetPosition();
			if (!std::isfinite(position.x) || !std::isfinite(position.y))
				continue;
			const auto x = static_cast<std::int32_t>(std::floor(position.x / kCellUnits));
			const auto y = static_cast<std::int32_t>(std::floor(position.y / kCellUnits));
			const std::uint64_t key = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) << 32) | static_cast<std::uint32_t>(y);
			persistent_.bySquare[key].push_back(ref);
		}
	}

	void Scene::CollectCellRefs(RE::TESObjectCELL* a_cell, std::int32_t a_x, std::int32_t a_y, std::vector<RE::NiPointer<RE::TESObjectREFR>>& o_refs,
		std::uint32_t* o_persistent) const
	{
		{
			auto& data = a_cell->GetRuntimeData();
			RE::BSSpinLockGuard lock(data.spinLock);
			o_refs.reserve(o_refs.size() + data.references.size());
			for (const auto& ref : data.references)
				if (ref)
					o_refs.push_back(ref);
		}
		// (46c) An interior holds all of its references itself (the worldspace pointer may still name the last exterior).
		if (a_cell->IsInteriorCell())
			return;
		// (45f) Persistent references of an exterior worldspace are held by its persistent ("sky")
		// cell, not by the grid cell they stand in (CommonLib's TES::ForEachReferenceInRange walks
		// both for that reason). They are taken with the grid cell whose square holds them.
		// (45j) From an index by square (a cell capture refreshes it, the check in TakeCellRefs reuses it).
		RefreshPersistent(o_persistent != nullptr);
		if (!persistent_.sky || persistent_.sky == a_cell)
			return;
		const std::uint64_t key = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(a_x)) << 32) | static_cast<std::uint32_t>(a_y);
		const auto it = persistent_.bySquare.find(key);
		if (it == persistent_.bySquare.end())
			return;
		for (const auto& ref : it->second) {
			o_refs.push_back(ref);
			if (o_persistent)
				++*o_persistent;
		}
	}

	const Scene::Cell* Scene::CapturedCellOf(RE::TESObjectREFR* a_ref) const
	{
		if (auto* parent = a_ref->GetParentCell()) {
			for (const auto& cell : cells_)
				if (cell->cell == parent)
					return cell.get();
		}
		const auto position = a_ref->GetPosition();
		const auto cx = static_cast<std::int32_t>(std::floor(position.x / kCellUnits));
		const auto cy = static_cast<std::int32_t>(std::floor(position.y / kCellUnits));
		auto* tes = RE::TES::GetSingleton();
		auto* worldSpace = tes ? tes->GetRuntimeData2().worldSpace : nullptr;
		auto* sky = worldSpace ? worldSpace->GetSkyCell() : nullptr;
		if (!sky || a_ref->GetParentCell() != sky)
			return nullptr;
		for (const auto& cell : cells_)
			if (cell->x == cx && cell->y == cy)
				return cell.get();
		return nullptr;
	}

	namespace
	{
		/// (45g) This node's own userData. CommonLib's NiAVObject::GetUserData() falls back to the
		/// parents, so the 45f walk stopped at the shape itself ("3D root differs" on every line).
		RE::TESObjectREFR* OwnUserData(RE::NiAVObject* a_node)
		{
			return REL::RelocateMember<RE::TESObjectREFR*>(a_node, 0x0F8, 0x110);
		}

		std::uint64_t MissKey(RE::FormID a_ref, std::string_view a_shape)
		{
			return (static_cast<std::uint64_t>(a_ref) << 32) ^ static_cast<std::uint64_t>(std::hash<std::string_view>()(a_shape) & 0xFFFFFFFFu);
		}
	}

	void Scene::DescribeMissedCasters()
	{
		const std::int64_t now = Qpc();
		struct ScopeTimer
		{
			float& out;
			std::int64_t start;
			~ScopeTimer() { out = static_cast<float>(static_cast<double>(Qpc() - start) * QpcMs()); }
		} scopeTimer{ times_.missed, now };
		times_.missedJudged = 0;
		auto flushLog = [&] {
			if (static_cast<double>(now - missedWindowStart_) * QpcMs() > kMissedLogWindowMs) {
				missedWindowStart_ = now;
				missedWindowCount_ = 0;
			}
			while (!missedBacklog_.empty() && missedWindowCount_ < kMissedLogBurst && stats_.missedDescribed < kMissedLogCap) {
				logger::warn("{}", missedBacklog_.front());
				missedBacklog_.pop_front();
				++missedWindowCount_;
				if (++stats_.missedDescribed == kMissedLogCap)
					logger::warn("[RayTracing] Missed caster: {} described, no further ones are logged this session (the page keeps counting)", kMissedLogCap);
			}
		};

		for (; !missAgain_.empty() && missAgain_.front().first <= currentFrame_; missAgain_.pop_front()) {
			RayTracingCasterFilter::ForgetMissed(missAgain_.front().second.get());
			geometryGrave_.push_back(std::move(missAgain_.front().second));
		}
		auto missed = RayTracingCasterFilter::TakeMissed();
		if (missed.empty()) {
			flushLog();
			return;
		}
		auto* tes = RE::TES::GetSingleton();
		auto* worldSpace = tes ? tes->GetRuntimeData2().worldSpace : nullptr;
		auto* sky = worldSpace ? worldSpace->GetSkyCell() : nullptr;
		const auto& roll = RayTracingSceneTable::TheRoll();

		constexpr std::uint32_t kMissedPerFrame = 8;
		const std::int64_t deadline = now + static_cast<std::int64_t>(0.25 / std::max(QpcMs(), 1e-9));
		std::uint32_t examined = 0;
		for (const auto& pointer : missed) {
			auto* geometry = pointer.get();
			if (!geometry || missedJudged_.contains(geometry))
				continue;
			// (45j) A few per frame: the rest are noted again the next time they are drawn.
			if (examined >= kMissedPerFrame || (examined > 0 && Qpc() >= deadline)) {
				RayTracingCasterFilter::ForgetMissed(geometry);
				continue;
			}
			++examined;
			++times_.missedJudged;
			// The reference that owns the shape: the nearest node carrying it as its own user data.
			RE::TESObjectREFR* ref = nullptr;
			RE::NiAVObject* root = nullptr;
			int depth = 0;
			for (RE::NiAVObject* node = geometry; node && depth < 64; node = node->parent, ++depth) {
				if (auto* owner = OwnUserData(node)) {
					ref = owner;
					root = node;
					break;
				}
			}
			using RayTracingSceneTable::Why;
			auto* parent = ref ? ref->GetParentCell() : nullptr;
			const bool persistentCell = parent && parent == sky;
			const Cell* square = ref ? CapturedCellOf(ref) : nullptr;
			using RayTracingSceneTable::Verdict;
			const auto standing = roll.Find(geometry);
			const bool actor = ref && FollowOf(ref) == Follow::Actor;
			MissReason bucket = actor ? MissReason::Character : BucketOf(standing.cls);
			std::string verdict = RayTracingSceneTable::Text(standing.why);
			bool pending = false;
			if (!ref && standing.why == Why::NotSeen) {
				bucket = MissReason::NoOwner;
				verdict = "no owning reference found (not part of a placed object)";
			} else if (standing.why == Why::NotSeen && !square) {
				bucket = persistentCell ? MissReason::PersistentUnmatched : MissReason::NeverCaptured;
				verdict = persistentCell ? "persistent reference whose square has no captured cell" : "its cell is not captured";
			} else {
				// THE check by the result (VerdictOf). Changing: its cell is being captured, or it was noted a moment ago with this standing (the walks and scans
				// have their turn; one the scene never met is taken once more meanwhile). What is being built may take half a minute, not for ever.
				constexpr std::uint32_t kMissSettles = 120, kBuildSettles = 1800;
				const bool building = standing.why == Why::Building || standing.why == Why::HeldBack;
				const auto [asked, first] = missAsked_.try_emplace(geometry, Asked{ currentFrame_, standing.why });
				if (asked->second.why != standing.why)
					asked->second = { currentFrame_, standing.why };
				const bool changing = currentFrame_ - asked->second.frame < (building ? kBuildSettles : kMissSettles) ||
				                      (square && (square->gathering || square->replacing)) || !cellRefs_.empty();
				const auto found = standing.Traced() ? Verdict::Pending : RayTracingSceneTable::VerdictOf(standing, changing);  // (traced: since the game drew it)
				pending = found == Verdict::Pending;
				if (pending && first && standing.why == Why::NotSeen && ref && !actor && !square->gathering && !objectIndex_.contains(ref))
					loaded_.push_back(RE::NiPointer<RE::TESObjectREFR>(ref));
				if (found == Verdict::Unanswered) {
					const bool other3D = ref && root != ref->Get3D();
					bucket = other3D && !actor ? MissReason::RootMismatch : MissReason::NoAnswer;
					verdict = other3D ? "it hangs under other 3D than its reference's" : std::format("no answer: '{}', and the game draws it", verdict);
				} else if (!actor && standing.why == Why::KindOff) {
					bucket = MissReason::ByChoice;
				} else if (!actor && standing.why >= Why::CutoutUnread && standing.why <= Why::Budget) {
					bucket = MissReason::ShapeSkipped;
				}
			}

			if (pending) {
				missAgain_.emplace_back(currentFrame_ + 60, RE::NiPointer<RE::BSGeometry>(geometry));  // not at once: the others have their turn
				++stats_.missedPending;
				continue;
			}
			missedJudged_.insert(geometry);
			if (bucket != MissReason::ByChoice)
				++stats_.missedConfirmed;
			++stats_.missedByReason[static_cast<int>(bucket)];
			if (standing.why < Why::Hidden)
				++stats_.missedRejected;
			else
				++stats_.missedCapturable;

			// The log: every distinct reference + shape once per session, except characters and the
			// leaves of trees (expected), rate-limited through a short backlog.
			if (bucket == MissReason::Character || bucket == MissReason::ByChoice || bucket == MissReason::AlphaTested || stats_.missedDescribed >= kMissedLogCap)
				continue;
			const std::string_view shapeName = geometry->name.c_str() ? std::string_view(geometry->name.c_str()) : std::string_view();
			if (missedBacklog_.size() >= 64 || !missedLogged_.insert(MissKey(ref ? ref->GetFormID() : 0, shapeName)).second)
				continue;
			const auto& b = geometry->worldBound;
			auto* base = ref ? ref->GetBaseObject() : nullptr;
			const bool parentCaptured = parent && std::any_of(cells_.begin(), cells_.end(), [&](const std::unique_ptr<Cell>& a_cell) { return a_cell->cell == parent; });
			missedBacklog_.push_back(std::format(
				"[RayTracing] Missed caster [{}]: '{}' (radius {:.0f} at {:.0f}, {:.0f}, {:.0f}); {}; reference {:08X} base {:08X} ({}{}{}){}; parent cell {:08X} ({}); square {}",
				kMissReasonNames[static_cast<int>(bucket)], shapeName, b.radius, b.center.x, b.center.y, b.center.z, verdict, ref ? ref->GetFormID() : 0u,
				base ? base->GetFormID() : 0u, base ? RE::FormTypeToString(base->GetFormType()) : std::string_view("no base"),
				ownStatics_.contains(ref) ? ", static with instances of its own" : "", ref && ref->IsPersistent() ? ", persistent" : "",
				ref && root && root != ref->Get3D() ? ", shape not under the reference's current 3D" : "", parent ? parent->GetFormID() : 0u,
				persistentCell ? "the worldspace's persistent cell" : (parentCaptured ? "captured" : "not captured"),
				square ? std::format("{},{} captured", square->x, square->y) : std::string("not captured")));
		}
		flushLog();
	}

	void Scene::EndFrame(RayTracingRT::Backend& a_backend)
	{
		const std::int64_t start = Qpc();
		const bool cells = !retiring_.empty();
		for (auto& cell : retiring_)
			Release(a_backend, *cell);
		retiring_.clear();
		for (auto& object : retiringObjects_)
			ReleaseObject(a_backend, *object);
		retiringObjects_.clear();
		if (!cells)  // (a whole cell is enough for one frame)
			ReleaseLeaving(a_backend, 0.3);
		times_.endFrame = static_cast<float>(static_cast<double>(Qpc() - start) * QpcMs());
		DrainGraves(0.3);
	}

	bool Scene::GetInteriorBounds(double o_min[3], double o_max[3]) const
	{
		// (46c) The box of every interior capture traced this frame.
		constexpr double kMargin = 256.0;
		bool any = false;
		for (const auto* list : { &cells_, &retiring_ }) {
			for (const auto& cell : *list) {
				if (!cell->interior || !cell->hasBounds)
					continue;
				for (int a = 0; a < 3; ++a) {
					o_min[a] = any ? std::min(o_min[a], cell->boundsMin[a] - kMargin) : cell->boundsMin[a] - kMargin;
					o_max[a] = any ? std::max(o_max[a], cell->boundsMax[a] + kMargin) : cell->boundsMax[a] + kMargin;
				}
				any = true;
			}
		}
		return any;
	}

	bool Scene::GetInteriorRect(float o_rect[4]) const
	{
		// The same area as the interior's trace takes (GetLoadedRect), also while nothing of it is in the chunks.
		return std::any_of(cells_.begin(), cells_.end(), [](const auto& a_cell) { return a_cell->interior; }) && GetLoadedRect(o_rect, true);
	}

	bool Scene::GetLoadedRect(float o_rect[4], bool a_includeRetiring) const
	{
		// (46c) An interior: the box of what was captured (or, before anything is, a wide square around its origin).
		for (const auto& cell : cells_) {
			if (!cell->interior)
				continue;
			double lo[3], hi[3];
			if (GetInteriorBounds(lo, hi)) {
				o_rect[0] = static_cast<float>(lo[0]);
				o_rect[1] = static_cast<float>(lo[1]);
				o_rect[2] = static_cast<float>(hi[0]);
				o_rect[3] = static_cast<float>(hi[1]);
			} else {
				constexpr float kReach = 65536.0f;
				o_rect[0] = static_cast<float>(cell->x) * kCellUnits - kReach;
				o_rect[1] = static_cast<float>(cell->y) * kCellUnits - kReach;
				o_rect[2] = static_cast<float>(cell->x + 1) * kCellUnits + kReach;
				o_rect[3] = static_cast<float>(cell->y + 1) * kCellUnits + kReach;
			}
			return true;
		}
		bool any = false;
		std::int32_t minX = INT32_MAX, minY = INT32_MAX, maxX = INT32_MIN, maxY = INT32_MIN;
		auto add = [&](const std::vector<std::unique_ptr<Cell>>& a_list) {
			for (const auto& cell : a_list) {
				if (cell->interior)
					continue;  // (46c) an interior that is leaving
				minX = std::min(minX, cell->x);
				minY = std::min(minY, cell->y);
				maxX = std::max(maxX, cell->x);
				maxY = std::max(maxY, cell->y);
				any = true;
			}
		};
		add(cells_);
		if (a_includeRetiring)
			add(retiring_);
		if (!any)
			return false;
		o_rect[0] = static_cast<float>(minX) * kCellUnits;
		o_rect[1] = static_cast<float>(minY) * kCellUnits;
		o_rect[2] = static_cast<float>(maxX + 1) * kCellUnits;
		o_rect[3] = static_cast<float>(maxY + 1) * kCellUnits;
		return true;
	}

	Scene::HandOffCounts Scene::HeldCounts(const RayTracingRT::Backend& a_backend) const
	{
		HandOffCounts counts;  // shown = ready but held
		for (const auto& cell : cells_) {
			if (!cell->shown) {
				++(Built(a_backend, *cell) ? counts.shown : counts.pending);
			}
			for (const auto& shape : cell->ownShapes)
				if (!shape.shown)
					++(shape.ready ? counts.shown : counts.pending);
		}
		for (const auto& object : objects_)
			for (const auto& shape : object->shapes)
				if (!shape.shown)
					++(shape.ready ? counts.shown : counts.pending);
		return counts;
	}

	Scene::HandOffCounts Scene::HandOff(const RayTracingRT::Backend& a_backend)
	{
		// (46g) Every ready item at once; the caster filter takes them on the next Update (before that frame's trace).
		HandOffCounts counts;
		for (auto& cell : cells_) {
			if (!cell->shown) {
				if (Built(a_backend, *cell)) {
					cell->shown = true;
					++counts.shown;
				} else {
					++counts.pending;
				}
			}
			for (auto& shape : cell->ownShapes) {
				if (shape.shown)
					continue;
				if (shape.ready) {
					shape.shown = true;
					++counts.shown;
				} else {
					++counts.pending;
				}
			}
		}
		for (auto& object : objects_) {
			for (auto& shape : object->shapes) {
				if (shape.shown)
					continue;
				if (shape.ready) {
					shape.shown = true;
					++counts.shown;
				} else {
					++counts.pending;
				}
			}
		}
		return counts;
	}

	// ---------------------------------------------------------------------------------------------
	// (47l, 47n) Foliage sway: tree-animated shapes traced with the game's wind, each plant with its own
	// ---------------------------------------------------------------------------------------------

	void Scene::MarkWindCandidate(ObjectShape& a_shape, RE::BSTriShape* a_triShape)
	{
		a_shape.windCandidate = false;
		if (!a_triShape)
			return;
		const auto& runtime = a_triShape->GetGeometryRuntimeData();
		auto* lighting = netimmerse_cast<RE::BSLightingShaderProperty*>(runtime.properties[RE::BSGeometry::States::kEffect].get());
		// (S1.1a) The rule: SceneCore::WindCandidate.
		a_shape.windCandidate = RayTracingSceneCore::WindCandidate(lighting != nullptr, lighting ? lighting->flags.underlying() : 0, runtime.rendererData != nullptr,
			runtime.rendererData ? RayTracingSceneCore::DescBits(runtime.rendererData->vertexDesc) : 0);
	}

	void Scene::ReleaseWind(RayTracingRT::Backend& a_backend, ObjectShape& a_shape)
	{
		a_shape.windReady = false;
		if (a_shape.windBlas == RayTracingRT::kInvalidBlas)
			return;
		// Its BLAS and posed vertices go behind the fence (a TLAS in flight may still name it); its source when no shape uses it.
		a_backend.ReleaseBlas(a_shape.windBlas);
		windInstances_.erase(a_shape.windBlas);
		a_shape.windBlas = RayTracingRT::kInvalidBlas;
		const auto it = windSources_.find(a_shape.key);
		if (it != windSources_.end() && (it->second.users <= 1 || --it->second.users == 0)) {
			a_backend.ReleaseWindSource(it->second.source);
			windSources_.erase(it);
		}
	}

	bool Scene::AcquireWind(RayTracingRT::Backend& a_backend, ObjectShape& a_shape, bool a_allowNewSource)
	{
		auto it = windSources_.find(a_shape.key);
		if (it == windSources_.end()) {
			if (!a_allowNewSource)
				return false;
			const auto frozen = meshes_.find(a_shape.key);
			if (frozen == meshes_.end())
				return false;
			if (frozen->second.windAlpha < 0) {
				a_shape.windNone = true;  // known: no vertex alpha, nothing sways
				return false;
			}
			++windNewSourcesThisFrame_;  // attempts (the CPU of the read and copy is what the cap bounds)
			auto* shape = a_shape.geometry ? a_shape.geometry->AsTriShape() : nullptr;
			static thread_local RawMesh mesh;
			static thread_local std::vector<float> local;
			// The same read and placement as the frozen mesh (same positions, same triangles in the same order).
			if (!shape || !ReadMesh(shape, false, mesh) || mesh.colorOffset == UINT32_MAX || mesh.normalOffset == UINT32_MAX ||
				!PlaceVertices(shape, mesh.vertexBytes.data(), mesh.vertexCount, mesh.stride, mesh.positionOffset, mesh.fullPrecision, 0.0, 0.0, local, true) ||
				local.size() != static_cast<std::size_t>(mesh.vertexCount) * 3) {
				a_shape.windNone = true;
				return false;
			}
			auto geometry = std::make_unique<RayTracingRT::WindGeometry>();
			// (S1.1a) The wind source's vertices (normal + vertex alpha): SceneCore::BuildWindGeometry.
			if (!RayTracingSceneCore::BuildWindGeometry(mesh, local, a_shape.key.kind == 0, *geometry)) {
				frozen->second.windAlpha = -1;  // every copy of this mesh stays frozen
				a_shape.windNone = true;
				return false;
			}
			frozen->second.windAlpha = 1;
			const std::uint32_t source = a_backend.CreateWindSource(std::move(geometry));
			if (source == UINT32_MAX) {
				a_shape.windNone = true;  // refused (size, VRAM budget): stays frozen until it is captured again
				return false;
			}
			it = windSources_.emplace(a_shape.key, WindSourceRef{ source, 0 }).first;
			++windStats_.newSources;
		}
		// Its own BLAS, first built at the mean of its sway now.
		const auto globals = RayTracingWind::FrameGlobals(currentFrame_);
		RE::NiNode* node = RayTracingWind::LeafNodeOf(a_shape.geometry.get());
		RayTracingWind::Pose pose;
		const float amplitude = RayTracingWind::Evaluate(node, globals, pose) ? pose.amplitude : 0.0f;
		const std::uint64_t overBudgetBefore = a_backend.GetWindStats().overBudget;
		const auto handle = a_backend.CreateWindBlas(it->second.source, amplitude);
		if (handle == RayTracingRT::kInvalidBlas) {
			if (it->second.users == 0) {
				a_backend.ReleaseWindSource(it->second.source);
				windSources_.erase(it);
			}
			if (a_backend.GetWindStats().overBudget != overBudgetBefore)
				windPauseUntil_ = currentFrame_ + kWindBudgetPauseFrames;  // the VRAM budget: no new wind BLAS for a while (it stays frozen)
			else
				a_shape.windNone = true;  // refused for good (bad data): stays frozen until it is captured again
			return false;
		}
		++it->second.users;
		++windNewInstancesThisFrame_;
		++windStats_.newInstances;
		a_shape.windBlas = handle;
		windInstances_[handle] = WindInstance{ a_shape.geometry, RE::NiPointer<RE::NiNode>(node), UINT32_MAX };
		return true;
	}

	void Scene::VisitWind(RayTracingRT::Backend& a_backend, ObjectShape& a_shape, std::int64_t a_deadline, bool a_allowNew, const double a_camera[3], float a_radius, bool a_sways)
	{
		if (!a_shape.windCandidate || !a_shape.geometry)
			return;
		if (a_shape.windNone) {
			++windStats_.still;
			return;
		}
		++windStats_.candidates;
		// Distance from the camera to the shape's bound (the engine fades the sway out with its node's distance; beyond the fade end
		// the plant does not move and the frozen BLAS is exact).
		const auto& bound = a_shape.geometry->worldBound;
		const double dx = bound.center.x - a_camera[0], dy = bound.center.y - a_camera[1], dz = bound.center.z - a_camera[2];
		const double distance = std::sqrt(dx * dx + dy * dy + dz * dz) - static_cast<double>(std::isfinite(bound.radius) ? std::max(bound.radius, 0.0f) : 0.0f);
		// One radius for whatever stands for the plant: it begins to sway inside a_radius and, swaying (a_sways: by this copy or the one it will take over
		// from), goes on to a little beyond.
		if (distance > (a_sways ? static_cast<double>(a_radius) * kWindReleaseScale + kWindRadiusMargin : static_cast<double>(a_radius))) {
			if (a_shape.windBlas != RayTracingRT::kInvalidBlas) {
				// Left the radius: back to the frozen BLAS (it does not move out there).
				ReleaseWind(a_backend, a_shape);
				++windStats_.released;
			}
			return;
		}
		if (a_shape.windBlas == RayTracingRT::kInvalidBlas) {
			const bool transition = transition_ || hold_;
			const std::uint32_t sourceCap = transition ? kWindNewSourcesTransition : kWindNewSourcesPerFrame;
			const std::uint32_t instanceCap = transition ? kWindNewInstancesTransition : kWindNewInstancesPerFrame;
			if (a_allowNew && windNewInstancesThisFrame_ < instanceCap && static_cast<std::int32_t>(currentFrame_ - windPauseUntil_) >= 0 && Qpc() < a_deadline)
				AcquireWind(a_backend, a_shape, windNewSourcesThisFrame_ < sourceCap);
		}
		++windStats_.inRadius;
		a_shape.windReady = a_shape.windBlas != RayTracingRT::kInvalidBlas && a_shape.ready && a_backend.IsBlasBuilt(a_shape.windBlas);
		if (a_shape.windReady)
			++windStats_.swaying;
		else if (!a_shape.windNone)
			++windStats_.waiting;
	}

	void Scene::UpdateWind(RayTracingRT::Backend& a_backend, std::int64_t a_deadline, bool a_allowNew)
	{
		windNewSourcesThisFrame_ = windNewInstancesThisFrame_ = 0;
		windStats_.candidates = windStats_.inRadius = windStats_.swaying = windStats_.waiting = windStats_.still = 0;
		windStats_.newInstances = windStats_.newSources = windStats_.released = 0;
		const bool on = SwayActive() && a_backend.WindAvailable() && RayTracingWind::Available() && RayTracingWind::TreeAnimsEnabled();
		if (!on) {
			if (windWasOn_) {
				// Every shape back to its frozen BLAS (released behind the fence; retiring captures too: traced frozen this frame).
				auto reset = [&](ObjectShape& a_shape) {
					ReleaseWind(a_backend, a_shape);
					a_shape.windNone = false;
				};
				for (const auto* list : { &cells_, &retiring_, &next_ })
					for (const auto& cell : *list)
						for (auto& shape : cell->ownShapes)
							reset(shape);
				for (const auto* list : { &objects_, &retiringObjects_, &leaving_ })
					for (const auto& object : *list)
						for (auto& shape : object->shapes)
							reset(shape);
				for (auto& [handle, instance] : windInstances_)  // every user released above; anything left is a bookkeeping slip
					a_backend.ReleaseBlas(handle);
				windInstances_.clear();
				for (auto& [key, source] : windSources_)
					a_backend.ReleaseWindSource(source.source);
				windSources_.clear();
				windWasOn_ = false;
			}
			RayTracingWind::SetActive(false);
			windStats_.sources = windStats_.instances = 0;
			windStats_.radius = 0.0f;
			return;
		}
		windWasOn_ = true;
		RayTracingWind::SetActive(true);
		// The radius: the engine's own fade end (beyond it every plant stands still: the frozen BLAS is exact), at most kWindMaxRadius.
		const auto globals = RayTracingWind::FrameGlobals(currentFrame_);
		float radius = kWindMaxRadius;
		if (globals.valid && globals.fadeEnd > 0.0f && globals.fadeEnd > globals.fadeStart)
			radius = std::min(globals.fadeEnd + kWindRadiusMargin, kWindMaxRadius);
		windStats_.radius = radius;
		double camera[3]{};
		if (const auto worldCamera = UpscalingCamera::GetWorldCamera(); worldCamera.rootCamera) {  // (54o) the world camera (off: the root node, as before)
			camera[0] = worldCamera.rootPosition.x;
			camera[1] = worldCamera.rootPosition.y;
			camera[2] = worldCamera.rootPosition.z;
		}
		ankerl::unordered_dense::set<const RE::BSGeometry*> swaying;  // the plants of the captures anew that sway now, by what stands for them
		const auto visit = [&](ObjectShape& a_shape, bool a_next) {
			VisitWind(a_backend, a_shape, a_deadline, a_allowNew, camera, radius, a_shape.windBlas != RayTracingRT::kInvalidBlas || (a_next && swaying.contains(a_shape.geometry.get())));
			if (!a_next && !next_.empty() && a_shape.windBlas != RayTracingRT::kInvalidBlas)
				swaying.insert(a_shape.geometry.get());
		};
		for (const auto& cell : cells_)
			for (auto& shape : cell->ownShapes)
				visit(shape, false);
		for (const auto& object : objects_)
			for (auto& shape : object->shapes)
				visit(shape, false);
		for (const auto& cell : next_)  // last (Capture's order); at this frame's sway when it takes over
			for (auto& shape : cell->ownShapes)
				visit(shape, true);
		windStats_.sources = static_cast<std::uint32_t>(windSources_.size());
		windStats_.instances = static_cast<std::uint32_t>(windInstances_.size());
	}

	void Scene::ChunkOverlapStats(const RayTracingRT::Backend& a_backend, std::uint32_t& o_cells, float& o_chunksPerCell, float& o_overlap) const
	{
		// (47q) A statistic for a later re-chunking decision (analysis-rt-ada-efficiency #5): nothing is changed.
		o_cells = 0;
		o_chunksPerCell = 0.0f;
		o_overlap = 0.0f;
		std::uint64_t chunks = 0;
		double summed = 0.0, intersections = 0.0;
		struct Box
		{
			float lo[3], hi[3];
		};
		std::vector<Box> boxes;
		for (const auto& cell : cells_) {
			if (cell->interior || cell->blas.empty())
				continue;
			++o_cells;
			boxes.clear();
			for (const auto handle : cell->blas) {
				Box b;
				if (!a_backend.GetBlasBounds(handle, b.lo, b.hi))
					continue;
				boxes.push_back(b);
			}
			chunks += boxes.size();
			auto volume = [](const float a_lo[3], const float a_hi[3]) {
				double v = 1.0;
				for (int a = 0; a < 3; ++a)
					v *= std::max(0.0, static_cast<double>(a_hi[a]) - static_cast<double>(a_lo[a]));
				return v;
			};
			for (std::size_t i = 0; i < boxes.size(); ++i) {
				summed += volume(boxes[i].lo, boxes[i].hi);
				for (std::size_t k = i + 1; k < boxes.size(); ++k) {
					float lo[3], hi[3];
					for (int a = 0; a < 3; ++a) {
						lo[a] = std::max(boxes[i].lo[a], boxes[k].lo[a]);
						hi[a] = std::min(boxes[i].hi[a], boxes[k].hi[a]);
					}
					intersections += volume(lo, hi);
				}
			}
		}
		if (o_cells > 0)
			o_chunksPerCell = static_cast<float>(static_cast<double>(chunks) / static_cast<double>(o_cells));
		if (summed > 0.0)
			o_overlap = static_cast<float>(intersections / summed);
	}

	std::uint32_t Scene::MarkLateWind(RayTracingRT::Backend& a_backend, const RayTracingRelevance::Region* a_exact)
	{
		// (47u) Every plant whose refit this frame was skipped (culled, not at this frame's pose): reachable by this frame's rays -> late.
		std::uint32_t late = 0;
		for (auto& [handle, instance] : windInstances_) {
			if (!a_backend.WindCulledStale(handle))
				continue;
			bool reachable = true;
			if (a_exact && instance.geometry) {
				float lo[3], hi[3];
				if (a_backend.GetWindReachBox(handle, lo, hi)) {
					const RE::NiTransform& world = instance.geometry->world;
					float m[3][3];
					for (int r = 0; r < 3; ++r)
						for (int c = 0; c < 3; ++c)
							m[r][c] = world.rotate.entry[r][c] * world.scale;
					const double t[3] = { world.translate.x, world.translate.y, world.translate.z };
					double wlo[3], whi[3];
					RayTracingRelevance::TransformBox(m, t, lo, hi, wlo, whi);
					reachable = a_exact->Meets(wlo, whi, kPlantMask, RayTracingRelevance::Rays::Reflection);
				}
			}
			if (reachable) {
				a_backend.SetWindLate(handle);
				instance.outsideFrames = 0;  // relevant again: not culled before it has been out for a while
				++late;
			}
		}
		return late;
	}

	void Scene::UpdateWindPoses(RayTracingRT::Backend& a_backend, std::uint32_t a_frame, const RayTracingRelevance::Region* a_relevance)
	{
		if (windInstances_.empty())
			return;
		if (a_frame != windPoseStatsFrame_) {
			windPoseStatsFrame_ = a_frame;
			windCulled_ = 0;  // (47u)
			windStats_.poses = windStats_.poseFaults = 0;
		}
		const auto globals = RayTracingWind::FrameGlobals(a_frame);
		for (auto& [handle, instance] : windInstances_) {
			if (instance.poseFrame == a_frame)
				continue;
			instance.poseFrame = a_frame;
			// The node the draw uses this frame (re-read: the shape's fade node may change; the one in use is held).
			RE::NiNode* node = RayTracingWind::LeafNodeOf(instance.geometry.get());
			if (node != instance.node.get())
				instance.node.reset(node);
			RayTracingWind::Pose pose;
			if (!RayTracingWind::Evaluate(node, globals, pose)) {
				++windStats_.poseFaults;
				instance.outsideFrames = 0;
				a_backend.SetWindCull(handle, false);  // (47u) never culled on a frame without its pose
				continue;  // the last pose stays
			}
			a_backend.SetWindPose(handle, pose.magnitude, pose.amplitude, pose.frequency, pose.timer);
			RayTracingWind::NoteEarly(node, pose, a_frame);
			++windStats_.poses;
			// (47u) Skip Updates That Cannot Affect the Image: outside the early region (last frame's rays, widened) for kCullAfterFrames
			// frames in a row -> no refit this frame (checked again against this frame's exact rays before the trace: MarkLateWind).
			bool cull = false;
			if (a_relevance && a_relevance->Valid() && instance.geometry) {
				bool reachable = true;
				float lo[3], hi[3];
				if (a_backend.GetWindReachBox(handle, lo, hi)) {
					const RE::NiTransform& world = instance.geometry->world;
					float m[3][3];
					for (int r = 0; r < 3; ++r)
						for (int c = 0; c < 3; ++c)
							m[r][c] = world.rotate.entry[r][c] * world.scale;
					const double t[3] = { world.translate.x, world.translate.y, world.translate.z };
					double wlo[3], whi[3];
					RayTracingRelevance::TransformBox(m, t, lo, hi, wlo, whi);
					reachable = a_relevance->Meets(wlo, whi, kPlantMask, RayTracingRelevance::Rays::Reflection);
				}
				instance.outsideFrames = reachable ? 0u : std::min(instance.outsideFrames + 1u, 1000000u);
				cull = instance.outsideFrames >= kCullAfterFrames;
			} else {
				instance.outsideFrames = 0;
			}
			a_backend.SetWindCull(handle, cull);
			windCulled_ += cull ? 1u : 0u;
		}
	}

	// ---- (54b) Scene snapshot: reflection material inputs (raw: the readers AcquireShapeMaterial / AcquireTerrainMaterial use) ---------------
	namespace
	{
		std::string SnapshotTextureName(const void* a_material, std::size_t a_offset)
		{
			RE::NiSourceTexture* source = nullptr;
			if (!RayTracingSnapshot::SafeCopy(&source, static_cast<const std::uint8_t*>(a_material) + a_offset, sizeof(source)) || !source)
				return {};
			const char* text = nullptr;
			if (!RayTracingSnapshot::SafeCopy(&text, reinterpret_cast<const std::uint8_t*>(source) + 0x10 /* NiObjectNET::name */, sizeof(text)) || !text)
				return {};
			char buffer[260]{};
			for (std::size_t i = 0; i + 1 < sizeof(buffer); ++i) {
				if (!RayTracingSnapshot::SafeCopy(&buffer[i], text + i, 1) || buffer[i] == '\0')
					break;
			}
			buffer[sizeof(buffer) - 1] = '\0';
			return buffer;
		}
	}

	json Scene::SnapshotMaterial(RayTracingSnapshot::Context& a_context, RE::BSGeometry* a_geometry)
	{
		json m;
		auto* lighting = netimmerse_cast<RE::BSLightingShaderProperty*>(a_geometry->GetGeometryRuntimeData().properties[RE::BSGeometry::States::kEffect].get());
		if (!lighting)
			return json{ { "lighting", false } };
		m["lighting"] = true;
		RawAlphaSource raw{};
		if (ReadAlphaSource(lighting, raw)) {
			m["uvTransform"] = { raw.uv[0], raw.uv[1], raw.uv[2], raw.uv[3] };
			m["materialAlpha"] = raw.materialAlpha;
			// (S1.1 minor 4) The diffuse path through production's own read (ReadDiffusePath: what IsVegetation / IsWindowMask read). The minor-2
			// read (SnapshotTextureName at 0x48) gave "" on every record of the 96 captures; the root cause is to be confirmed on the minor-4 test
			// capture (diffusePathLegacy keeps the old read beside it for that check).
			char diffuse[512]{};
			const std::string path = ReadDiffusePath(lighting, diffuse) ? std::string(diffuse) : std::string();
			m["diffusePath"] = path;
			m["diffusePathLegacy"] = lighting->material ? SnapshotTextureName(lighting->material, 0x48) : std::string();
			std::string error;
			if (raw.texture) {
				const std::string id = a_context.WriteTexture(raw.texture, path, "diffuse", error);
				if (!id.empty())
					m["diffuse"] = id;
				if (!error.empty())
					m["diffuseError"] = error;
			}
		} else {
			m["diffuseError"] = "no readable diffuse texture";
		}
		if (lighting->material)
			m["normalPath"] = SnapshotTextureName(lighting->material, 0x58);
		RayTracingRT::MaterialEmission emission;
		ReadShapeEmission(a_geometry, lighting, emission);
		json e{ { "emits", emission.emits }, { "ownProduct", { emission.ownProduct[0], emission.ownProduct[1], emission.ownProduct[2] } },
			{ "color", { emission.color[0], emission.color[1], emission.color[2] } }, { "mult", emission.mult }, { "glowMap", emission.glowMap },
			{ "externalEmittance", emission.source != nullptr }, { "externalIsRegion", emission.region != nullptr } };
		if (emission.source) {
			float color[3]{};
			if (RayTracingSnapshot::SafeCopy(color, emission.source, sizeof(color)))
				e["externalColorNow"] = { color[0], color[1], color[2] };
		}
		if (emission.glowMap && emission.glowTexture) {
			const std::string path = lighting->material ? SnapshotTextureName(lighting->material, 0xA0) : std::string();
			e["glowPath"] = path;
			std::string error;
			const std::string id = a_context.WriteTexture(emission.glowTexture, path, "glow", error);
			if (!id.empty())
				e["glow"] = id;
			if (!error.empty())
				e["glowError"] = error;
		}
		m["emission"] = std::move(e);
		m["truePbr"] = IsTruePbr(lighting);
		return m;
	}

	json Scene::SnapshotTerrainMaterial(RayTracingSnapshot::Context& a_context, RE::BSTriShape* a_shape)
	{
		auto* lighting = a_shape ? netimmerse_cast<RE::BSLightingShaderProperty*>(a_shape->GetGeometryRuntimeData().properties[RE::BSGeometry::States::kEffect].get()) : nullptr;
		if (!lighting)
			return json{ { "error", "no landscape Lighting property" } };
		RayTracingRT::TerrainLayerSource layers{};
		std::uint32_t pad = 0;
		const bool pbr = ReadPbrLandscapeTextures(lighting, layers, pad);
		if (!pbr) {
			layers = {};
			pad = 0;
			if (!ReadLandscapeTextures(lighting, layers))
				return json{ { "error", "landscape textures unreadable" } };
		}
		json list = json::array();
		for (int i = 0; i < 6; ++i) {
			if (!layers.texture[i]) {
				list.push_back(nullptr);
				continue;
			}
			std::string error;
			const std::string id = a_context.WriteTexture(layers.texture[i], {}, "landscape", error);
			list.push_back(id.empty() ? json{ { "error", error } } : json(id));
		}
		return json{ { "pbr", pbr }, { "pbrPad", pad }, { "layers", list }, { "note", "layer 0 = base; tint = the quadrant's vertex colours (land blob)" } };
	}
}
