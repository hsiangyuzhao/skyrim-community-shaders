// (54b) Scene snapshot: the parts that read the RT services' own records (Scene, Characters, the point-light selector). The writer and the
// shared engine reads are in SceneSnapshot.cpp; the format is specs\spec-batch54b.md.
#include "Characters.h"
#include "PointLights.h"
#include "Scene.h"
#include "SceneSnapshot.h"
#include "Wind.h"

#include "Utils/LightCensus.h"

#include <format>
#include <unordered_set>

namespace
{
	using json = nlohmann::json;
	std::string Hex(std::uint64_t a_value) { return SnapshotIO::Hex(a_value); }
	std::string Address(const void* a_pointer) { return SnapshotIO::Hex(reinterpret_cast<std::uintptr_t>(a_pointer)); }
	json Vec3(const double a_v[3]) { return json::array({ a_v[0], a_v[1], a_v[2] }); }

	/// NiSwitchNode::index (0x12C SE/AE, 0x154 VR), as Scene.cpp reads it; -1 = not a switch node.
	std::int32_t ActiveSwitchChild(RE::NiNode* a_node)
	{
		if (!netimmerse_cast<RE::NiSwitchNode*>(a_node))
			return -1;
		return REL::RelocateMember<std::int32_t>(a_node, 0x12C, 0x154);
	}

	std::uint32_t LastUpdatedFrame(const RE::NiAVObject* a_object)
	{
		std::uint32_t value = 0;
		RayTracingSnapshot::SafeCopy(&value, reinterpret_cast<const std::uint8_t*>(a_object) + 0x104, sizeof(value));
		return value;
	}

	/// (S1.1b) A shape's record (both columns, twins): what the capture decided and the data-driven class beside it.
	json RecordJson(const RayTracingShapeClass::ShapeRecord& a_r)
	{
		namespace SCL = RayTracingShapeClass;
		return json{ { "recordId", a_r.recordId }, { "kind", SCL::KindName(a_r.kind) },
			{ "data", { { "class", SCL::DataClassName(a_r.dataClass) }, { "rule", SCL::RuleName(a_r.dataRule) }, { "confidence", SCL::ConfidenceName(a_r.confidence) },
						  { "alphaMode", a_r.alphaMode } } },
			{ "legacy", { { "hairKind", a_r.legacyHairKind }, { "partClass", a_r.legacyPartClass }, { "physics", a_r.legacyPhysics }, { "tinyFace", a_r.legacyTinyFace },
							{ "vegetation", a_r.legacyVegetation }, { "windowMask", a_r.legacyWindowMask }, { "edgeOnlyOpaque", a_r.legacyEdgeOnlyOpaque },
							{ "blendTraced", a_r.legacyBlendTraced }, { "category", a_r.legacyCategory } } },
			{ "twin", { { "of", a_r.twinOf }, { "role", static_cast<int>(a_r.twinRole) } } } };
	}

	/// The common per-shape record: identity, transforms with frame stamps, classification inputs, raw mesh, alpha.
	json ShapeRecord(RayTracingSnapshot::Context& a_context, RE::BSGeometry* a_geometry, RE::TESObjectREFR* a_ref, bool a_mesh)
	{
		json s = RayTracingSnapshot::GeometryIdentity(a_geometry, a_ref);
		s["inputs"] = RayTracingSnapshot::ShaderInputs(a_geometry);
		s["world"] = RayTracingSnapshot::TransformJson(a_geometry->world);
		s["previousWorld"] = RayTracingSnapshot::TransformJson(a_geometry->previousWorld);
		s["lastUpdatedFrame"] = LastUpdatedFrame(a_geometry);
		// (R3) previousWorld is the transform before this frame's update only when the engine updated the shape this frame; an idle shape keeps
		// an older one (its age is not knowable from one frame).
		if (a_context.referenceUpdateValid)
			s["previousWorldAge"] = LastUpdatedFrame(a_geometry) == a_context.referenceUpdateFrame ? "updated this frame (previousWorld = before this frame's update)" :
			                                                                                       "not updated this frame (previousWorld may be older than one frame)";
		s["snapshotFrame"] = a_context.frame;
		if (a_mesh)
			s["mesh"] = a_context.WriteMesh(a_geometry);
		s["material"] = RayTracingScene::Scene::SnapshotMaterial(a_context, a_geometry);  // reflection inputs (48f; F1-F4)
		const auto& in = s["inputs"];
		if (in.value("alphaTest", false) || in.value("alphaBlend", false)) {
			json alpha = RayTracingSnapshot::AlphaInputs(a_context, a_geometry);
			alpha["rtMaterial"] = RayTracingScene::Scene::SnapshotAlphaMaterial(a_geometry);
			s["alpha"] = std::move(alpha);
		}
		return s;
	}
}

namespace RayTracingScene
{
	json Scene::SnapshotAlphaMaterial(RE::BSGeometry* a_geometry)
	{
		AlphaSource source;
		if (!GetAlphaSource(a_geometry, source, true))
			return json{ { "traceable", false } };
		const auto& m = source.material;
		return json{ { "traceable", true }, { "threshold", m.threshold }, { "alphaScale", m.alphaScale },
			{ "uvTransform", { m.uvTransform[0], m.uvTransform[1], m.uvTransform[2], m.uvTransform[3] } }, { "flags", m.flags },
			{ "vertexAlpha", source.vertexAlpha }, { "texture", Address(source.texture) } };
	}

	json Scene::WriteSnapshot(RayTracingSnapshot::Context& a_context) const
	{
		struct RefEntry
		{
			RE::TESObjectREFR* ref;
			int kind;  // -1 cell static, else ObjectKind
		};
		std::vector<RefEntry> refs;
		std::unordered_set<const RE::TESObjectREFR*> seen;
		for (const auto& object : objects_) {
			if (object && object->ref && seen.insert(object->ref.get()).second)
				refs.push_back({ object->ref.get(), static_cast<int>(object->kind) });
		}
		for (const auto& cell : cells_) {
			if (!cell)
				continue;
			for (const auto& tracked : cell->tracked)
				if (tracked.ref && seen.insert(tracked.ref.get()).second)
					refs.push_back({ tracked.ref.get(), -1 });
		}
		std::uint32_t shapes = 0, accepted = 0, captured = 0, meshErrors = 0, no3D = 0;
		std::unordered_set<const RE::BSGeometry*> walked;  // (S1.1 v4) the unreachable_from_3d cross-check
		std::map<std::string, std::uint32_t> skipped;
		const std::size_t meshesBefore = a_context.meshes.size();
		const std::uint8_t alphaKinds = AlphaKinds();
		for (const auto& entry : refs) {
			RE::NiAVObject* root = entry.ref->Get3D();
			if (!root) {
				++no3D;
				a_context.folder->WriteLine("geometry/refs_without_3d.jsonl", json{ { "refFormID", Hex(entry.ref->GetFormID()) }, { "kind", entry.kind } });
				continue;
			}
			const bool allowTreeAnim = entry.kind == static_cast<int>(ObjectKind::Tree);
			const bool allowCutout = entry.kind != static_cast<int>(ObjectKind::Tree) && config_.cutoutAsOpaque;
			// Depth-first walk with the reasons a whole subtree is left out (as CaptureObject / CollectObjectShapes do).
			struct Item
			{
				RE::NiAVObject* object;
				int depth;
				const char* inherited;
				bool offSwitch;   // (S1.1 v4) under a switch node branch that is not the active one (the "drawn" predicate inputs)
				bool appCulled;   // (S1.1 v4) an ancestor (or itself, for a node) is AppCulled
			};
			std::vector<Item> stack{ { root, 0, nullptr , false, false } };
			while (!stack.empty()) {
				const Item item = stack.back();
				stack.pop_back();
				if (!item.object || item.depth > 64)
					continue;
				const bool hidden = item.object->GetFlags().any(RE::NiAVObject::Flag::kHidden);
				const char* inherited = item.inherited ? item.inherited : (hidden ? "hidden node" : nullptr);
				if (auto* node = item.object->AsNode()) {
					const char* childReason = inherited;
					if (!childReason && netimmerse_cast<RE::NiBillboardNode*>(node))
						childReason = "under a camera-facing billboard node";
					const std::int32_t active = ActiveSwitchChild(node);
					auto& children = node->GetChildren();
					// (S1.1 v4) The full slot range (capacity), as production iterates (range-for over begin() .. end()): after a DetachChild the array
					// has null holes and size() (_size, the non-null count) no longer bounds the used slots. The minor-2 walk stopped at size() - 1
					// and lost the last non-null children and their subtrees (s11-definitions amendment 2).
					const std::uint16_t capacity = children.begin() ? children.capacity() : 0;
					std::uint16_t freeIdx = 0;
					RayTracingSnapshot::SafeCopy(&freeIdx, reinterpret_cast<const std::uint8_t*>(&children) + 0x12, sizeof(freeIdx));  // NiTArray::_freeIdx (private)
					const bool appCulled = item.appCulled || node->GetAppCulled();
					std::uint32_t nulls = 0;
					for (std::int32_t i = static_cast<std::int32_t>(capacity) - 1; i >= 0; --i) {
						auto* child = children[static_cast<std::uint16_t>(i)].get();
						if (!child) {
							++nulls;
							continue;
						}
						const bool offSwitch = active >= 0 && i != active;
						const char* reason = childReason;
						if (!reason && offSwitch)
							reason = "inactive child of a switch node";
						stack.push_back({ child, item.depth + 1, reason, item.offSwitch || offSwitch, appCulled });
					}
					a_context.folder->WriteLine("geometry/nodes.jsonl", json{ { "refFormID", Hex(entry.ref->GetFormID()) }, { "node", Address(node) }, { "name", node->name.c_str() },
						{ "depth", item.depth }, { "capacity", capacity }, { "freeIdx", freeIdx }, { "size", children.size() }, { "nullSlots", nulls }, { "activeSwitchChild", active } });
					continue;
				}
				auto* geometry = item.object->AsGeometry();
				if (!geometry)
					continue;
				++shapes;
				walked.insert(geometry);
				MissReason bucket = MissReason::Other;
				bool alpha = false, foliage = false;
				const char* reason = inherited;
				if (!reason)
					reason = ShapeRejectReason(geometry, allowTreeAnim, allowCutout, nullptr, &bucket, alphaKinds, &alpha, &foliage);
				const bool inRt = capturedGeometries_.contains(geometry);
				captured += inRt ? 1u : 0u;
				json s = ShapeRecord(a_context, geometry, entry.ref, true);
				s["refKind"] = entry.kind < 0 ? "cell" : (entry.kind == static_cast<int>(ObjectKind::Tree) ? "tree" : (entry.kind == static_cast<int>(ObjectKind::Item) ? "item" : "movable"));
				s["accepted"] = reason == nullptr;
				if (reason) {
					s["skipReason"] = reason;
					s["skipBucket"] = kMissReasonNames[static_cast<int>(bucket)];
					++skipped[reason];
				} else {
					++accepted;
					s["asAlpha"] = alpha;
					s["foliage"] = foliage;
				}
				s["twoSided"] = IsTwoSided(geometry);
				s["vegetation"] = IsVegetation(geometry);
				s["inRtScene"] = inRt;
				if (const auto* record = FindRecord(geometry))
					s["record"] = RecordJson(*record);  // (S1.1b)
				// (S1.1 v4) The inputs of a "drawn" predicate (not consumed: production traces inactive switch branches, a separate question).
				{
					bool reachesRoot = false;
					for (const RE::NiAVObject* up = geometry; up && !reachesRoot; up = up->parent)
						reachesRoot = up == root;
					s["drawnInputs"] = json{ { "activeAtEverySwitch", !item.offSwitch }, { "appCulledAncestor", item.appCulled || geometry->GetAppCulled() }, { "reachesRoot", reachesRoot } };
				}
				if (s["mesh"].contains("error"))
					++meshErrors;
				a_context.folder->WriteLine("geometry/shapes.jsonl", s);
			}
		}
		// Land quadrants (RT reflections' terrain, 48a): per captured exterior cell its four quadrant shapes with the engine's CPU vertex copy, and
		// the land's raw arrays (the heights fallback ReadTerrainQuad uses, layer weights, vertex colours, normals) whatever the switch.
		std::uint32_t terrainCells = 0, terrainInRt = 0;
		for (const auto& cell : cells_) {
			if (!cell || cell->interior || !cell->cell)
				continue;
			auto* land = cell->cell->GetRuntimeData().cellLand;
			if (!land || !land->loadedData)
				continue;
			++terrainCells;
			const bool inRt = cell->terrainBlas != RayTracingRT::kInvalidBlas;
			terrainInRt += inRt ? 1u : 0u;
			auto* data = land->loadedData;
			json t{ { "cellFormID", Hex(cell->formID) }, { "grid", { cell->x, cell->y } }, { "origin", { static_cast<double>(cell->x) * kCellUnits, static_cast<double>(cell->y) * kCellUnits } },
				{ "inRtTerrain", inRt }, { "terrainSwitch", terrain_ }, { "heightExtents", { data->heightExtents.x, data->heightExtents.y } } };
			std::vector<std::uint8_t> arrays(0x4840);
			if (RayTracingSnapshot::SafeCopy(arrays.data(), reinterpret_cast<const std::uint8_t*>(data) + 0x20, arrays.size()))
				t["landArrays"] = json{ { "data", a_context.WriteBlob("geometry/meshes.bin", arrays.data(), arrays.size()) },
					{ "layout", "TESObjectLAND::LoadedLandData from +0x20: float heights[4][289] (world z), int8 percents[4][289][6], int8 colors[4][289][3], CHAR_NORM normals[4][289] (3 bytes); 289 = 17 x 17 per quadrant, quadrant q covers x half q & 1, y half q >> 1" } };
			json quads = json::array();
			for (int q = 0; q < 4; ++q) {
				auto* shape = data->geom[q].get();
				if (!shape) {
					quads.push_back(nullptr);
					continue;
				}
				json s = ShapeRecord(a_context, shape, nullptr, true);
				s["quadrant"] = q;
				s["terrainMaterial"] = SnapshotTerrainMaterial(a_context, shape);
				s["note"] = "land: the engine draws the 16 x 16 quad grid, not this mesh's index copy (Scene::ReadMesh)";
				quads.push_back(std::move(s));
			}
			t["quadrants"] = std::move(quads);
			a_context.folder->WriteLine("geometry/terrain.jsonl", t);
		}
		a_context.folder->Close("geometry/terrain.jsonl");
		a_context.folder->Close("geometry/shapes.jsonl");
		a_context.folder->Close("geometry/meshes.jsonl");
		a_context.folder->Close("geometry/refs_without_3d.jsonl");
		a_context.folder->Close("geometry/nodes.jsonl");
		// (S1.1 v4) Cross-check: every object / cut-out shape production holds was reached by the walk (expected 0 lines since the full-capacity
		// walk; minor 2 missed 140 in the 4 pairs).
		std::uint32_t unreachable = 0;
		auto crossCheck = [&](const ObjectShape& a_shape, const char* a_where) {
			if (!a_shape.geometry || walked.contains(a_shape.geometry.get()))
				return;
			++unreachable;
			a_context.folder->WriteLine("geometry/unreachable_from_3d.jsonl", json{ { "geometry", Address(a_shape.geometry.get()) }, { "name", a_shape.geometry->name.c_str() }, { "where", a_where },
				{ "unreachable_from_3d", true } });
		};
		for (const auto& object : objects_)
			if (object)
				for (const auto& shape : object->shapes)
					crossCheck(shape, "object");
		for (const auto& cell : cells_)
			if (cell)
				for (const auto& shape : cell->alphaShapes)
					crossCheck(shape, "cell cut-out");
		a_context.folder->Close("geometry/unreachable_from_3d.jsonl");
		json reasons = json::object();
		for (const auto& [reason, count] : skipped)
			reasons[reason] = count;
		a_context.folder->WriteJson("geometry/terrain_summary.json", json{ { "cells", terrainCells }, { "inRtTerrain", terrainInRt }, { "terrainSwitch", terrain_ } });
		return json{ { "references", refs.size() }, { "terrainCells", terrainCells }, { "terrainInRt", terrainInRt }, { "terrainSwitch", terrain_ }, { "referencesWithout3D", no3D }, { "unreachableFrom3D", unreachable }, { "shapes", shapes }, { "accepted", accepted }, { "inRtScene", captured },
			{ "skippedByReason", reasons }, { "meshesWritten", a_context.meshes.size() - meshesBefore }, { "meshErrors", meshErrors },
			{ "cells", cells_.size() }, { "interior", stats_.interior },
			{ "config", { { "buildings", config_.buildings }, { "objects", config_.objects }, { "trees", config_.trees }, { "foliage", static_cast<int>(config_.foliage) },
							{ "cutouts", config_.cutouts }, { "cutoutAsOpaque", config_.cutoutAsOpaque }, { "windowMasks", config_.windowMasks },
							{ "strictAlpha", config_.strictAlpha } } } };
	}

	json Scene::WindSnapshot(std::uint32_t a_frame) const
	{
		json instances = json::array();
		const auto globals = RayTracingWind::FrameGlobals(a_frame);
		for (const auto& [handle, instance] : windInstances_) {
			json w;
			w["blas"] = handle;
			if (instance.geometry) {
				w["geometry"] = Address(instance.geometry.get());
				w["shape"] = instance.geometry->name.c_str();
			}
			w["node"] = Address(instance.node.get());
			w["poseFrame"] = instance.poseFrame;
			RayTracingWind::Pose pose;
			if (RayTracingWind::Evaluate(instance.node.get(), globals, pose))
				w["current"] = json{ { "treeParams", { 0.0f, pose.magnitude, pose.amplitude, pose.frequency } }, { "windTimerX", pose.timer } };
			if (instance.node && RayTracingWind::Available()) {
				float timer = 0.0f, previous = 0.0f;
				if (RayTracingWind::ReadTimer(instance.node.get(), timer))
					w["nodeTimer"] = timer;
				// The engine's "previous" timer (+0x168): the node's timer at its last Lighting draw; WindTimers.y = 6 x this (54a).
				if (RayTracingSnapshot::SafeCopy(&previous, reinterpret_cast<const std::uint8_t*>(instance.node.get()) + 0x168, sizeof(previous)))
					w["previous"] = json{ { "nodeTimer", previous }, { "windTimerY", previous * 6.0f },
						{ "note", "TreeParams of the previous frame are not stored by the engine; magnitude / amplitude / frequency assumed unchanged" } };
				if (auto it = windClocks_.find(instance.node.get()); it != windClocks_.end())
					w["clock"] = json{ { "last", it->second.last }, { "rate", it->second.rate }, { "frame", it->second.frame }, { "learned", it->second.learned } };
			}
			instances.push_back(std::move(w));
		}
		return json{ { "globals", { { "valid", globals.valid }, { "magnitude", globals.magnitude }, { "fadeStart", globals.fadeStart }, { "fadeEnd", globals.fadeEnd } } },
			{ "swayActive", SwayActive() }, { "instances", instances } };
	}
}

namespace RayTracingCharacters
{
	json Characters::WriteSnapshot(RayTracingSnapshot::Context& a_context) const
	{
		std::uint32_t actorCount = 0, shapeCount = 0, skinned = 0;
		// (R3) The newest skinning frame among the tracked skin instances: a palette with an older frameID was not rebuilt yet this frame (at
		// trace time an actor not drawn yet this frame -- shadow maps included -- still holds an older palette).
		std::uint32_t skinReference = 0;
		for (const auto* list : { &actors_, &retiring_ })
			for (const auto& actor : *list)
				if (actor)
					for (const auto& shape : actor->shapes)
						if (shape && shape->skin)
							skinReference = std::max(skinReference, shape->skin->frameID);
		auto writeActor = [&](const Actor& a_actor, bool a_retiring) {
			++actorCount;
			json a;
			a["refFormID"] = a_actor.ref ? Hex(a_actor.ref->GetFormID()) : "";
			a["name"] = ActorName(a_actor.ref.get());
			a["player"] = a_actor.player;
			a["serial"] = a_actor.serial;
			a["origin"] = Vec3(a_actor.origin);
			a["bodyOnly"] = a_actor.bodyOnly;
			a["culled"] = a_actor.culled;
			a["retiring"] = a_retiring;
			// (S1.1 minor 4) Follower flag and the root bound (Characters::Capture's placement check reads it).
			a["follower"] = a_actor.ref && a_actor.ref->As<RE::Actor>() && a_actor.ref->As<RE::Actor>()->IsPlayerTeammate();
			if (a_actor.root) {
				const auto& b = a_actor.root->worldBound;
				a["rootWorldBound"] = json::array({ b.center.x, b.center.y, b.center.z, b.radius });
			}
			if (a_actor.root)
				a["rootWorld"] = RayTracingSnapshot::TransformJson(a_actor.root->world);
			a_context.folder->WriteLine("characters/actors.jsonl", a);
			auto writeShape = [&](const Shape& a_shape, bool a_retiringShape) {
				if (!a_shape.geometry)
					return;
				++shapeCount;
				auto* geometry = a_shape.geometry.get();
				const bool isSkinned = a_shape.skin != nullptr;
				json s = ShapeRecord(a_context, geometry, a_actor.ref.get(), !isSkinned && !a_shape.face);
				s["actorSerial"] = a_actor.serial;
				s["retiring"] = a_retiringShape;
				s["partClass"] = a_shape.PartClass();
				// (S1.1 minor 4) The data-driven class's engine inputs: head part type, biped object.
				s["headPartType"] = Characters::SnapshotHeadPartType(geometry->name.c_str(), a_actor.ref.get());
				s["headPartTypeData"] = Characters::SnapshotHeadPartTypeData(geometry->name.c_str(), a_actor.ref.get());  // (S1.1 review) + race defaults
				{
					const auto biped = Characters::SnapshotBipedOf(geometry, a_actor.ref.get());
					s["biped"] = json{ { "slot", biped.slot }, { "itemFormID", Hex(biped.itemFormID) }, { "itemFormType", biped.itemFormType }, { "addonFormID", Hex(biped.addonFormID) },
						{ "isSkin", biped.isSkin } };
				}
				s["physics"] = a_shape.Physics();
				s["hair"] = a_shape.Hair();
				s["record"] = RecordJson(a_shape.record);  // (S1.1b)
				s["alphaPart"] = a_shape.alpha;
				s["face"] = a_shape.face;
				s["grouped"] = a_shape.grouped;
				s["drawable"] = a_shape.drawable;
				s["registered"] = a_shape.registered;
				s["signature"] = Hex(a_shape.signature);
				s["content"] = Hex(a_shape.content);
				s["restCaptureSerial"] = json{ { "capturedFrame", a_shape.capturedFrame }, { "skinHandle", a_shape.handle } };
				s["vertices"] = a_shape.vertices;
				s["triangles"] = a_shape.triangles;
				// Our bone matrices of this frame (12 floats each, relative to the origin) and the origin: what the RT skinning used.
				s["ourOrigin"] = Vec3(a_shape.origin);
				if (!a_shape.matrices.empty())
					s["ourMatrices"] = a_context.WriteBlob("characters/blobs.bin", a_shape.matrices.data(), a_shape.matrices.size() * sizeof(float));
				json bones = json::array();
				for (const auto& bone : a_shape.bones) {
					json b;
					b["skinToBone"] = RayTracingSnapshot::TransformJson(bone.skinToBone);
					if (bone.node) {
						b["node"] = bone.node->name.c_str();
						b["world"] = RayTracingSnapshot::TransformJson(bone.node->world);
						b["previousWorld"] = RayTracingSnapshot::TransformJson(bone.node->previousWorld);
					}
					bones.push_back(std::move(b));
				}
				s["bones"] = std::move(bones);
				if (isSkinned) {
					++skinned;
					auto* skin = a_shape.skin.get();
					json k;
					k["frameID"] = skin->frameID;
					k["frameIDReference"] = skinReference;
					k["frameIDLag"] = skinReference - skin->frameID;
					k["paletteAge"] = skin->frameID == skinReference ? "current: rebuilt this frame (prevBoneMatrices = the palette before it: one frame old only if the actor was also skinned last frame)" :
					                                                  "stale: not rebuilt yet this frame (boneMatrices = an older frame's, prevBoneMatrices older still)";
					k["numMatrices"] = skin->numMatrices;
					k["numRegisters"] = skin->numRegisters;
					k["allocatedSize"] = skin->allocatedSize;
					const std::uint32_t paletteBytes = std::min<std::uint32_t>(skin->allocatedSize, 1u << 20);
					std::vector<std::uint8_t> palette(paletteBytes);
					if (paletteBytes && skin->boneMatrices && RayTracingSnapshot::SafeCopy(palette.data(), skin->boneMatrices, paletteBytes))
						k["boneMatrices"] = a_context.WriteBlob("characters/blobs.bin", palette.data(), palette.size());
					if (paletteBytes && skin->prevBoneMatrices && RayTracingSnapshot::SafeCopy(palette.data(), skin->prevBoneMatrices, paletteBytes))
						k["prevBoneMatrices"] = a_context.WriteBlob("characters/blobs.bin", palette.data(), palette.size());
					if (skin->rootParent)
						k["rootParent"] = json{ { "name", skin->rootParent->name.c_str() }, { "world", RayTracingSnapshot::TransformJson(skin->rootParent->world) } };
					if (auto* data = skin->skinData.get()) {
						k["rootParentToSkin"] = RayTracingSnapshot::TransformJson(data->rootParentToSkin);
						k["skinDataBones"] = data->bones;
					}
					if (auto* partition = skin->skinPartition.get()) {
						json p;
						const std::uint64_t drawn = Characters::SnapshotPartitionMask(skin, partition->numPartitions);  // (S1.1 minor 4)
						p["numPartitions"] = partition->numPartitions;
						p["vertexCount"] = partition->vertexCount;
						json parts = json::array();
						for (std::uint32_t i = 0; i < partition->numPartitions && i < 64; ++i) {
							RE::NiSkinPartition::Partition part{};
							if (!RayTracingSnapshot::SafeCopy(&part, &partition->partitions[i], sizeof(part)))
								break;
							json q{ { "vertices", part.vertices }, { "triangles", part.triangles }, { "numBones", part.numBones }, { "bonesPerVertex", part.bonesPerVertex } };
							q["visible"] = (drawn & (1ull << i)) != 0;
							std::vector<std::uint16_t> palette16(part.numBones);
							if (part.numBones && RayTracingSnapshot::SafeCopy(palette16.data(), part.bones, palette16.size() * 2))
								q["bones"] = a_context.WriteBlob("characters/blobs.bin", palette16.data(), palette16.size() * 2);
							RE::BSGraphics::TriShape buffer{};
							if (part.buffData && RayTracingSnapshot::SafeCopy(&buffer, part.buffData, sizeof(buffer))) {
								std::uint64_t descBits = 0;
								std::memcpy(&descBits, &buffer.vertexDesc, sizeof(descBits));
								q["vertexDesc"] = Hex(descBits);
								if (buffer.rawIndexData && part.triangles) {
									std::vector<std::uint16_t> indices(static_cast<std::size_t>(part.triangles) * 3);
									if (RayTracingSnapshot::SafeCopy(indices.data(), buffer.rawIndexData, indices.size() * 2))
										q["indices"] = a_context.WriteBlob("characters/blobs.bin", indices.data(), indices.size() * 2);
								}
								if (i == 0 && buffer.rawVertexData && partition->vertexCount) {
									// The shared rest vertex buffer (positions, normals, bone weights and indices in the engine's layout).
									const std::uint32_t stride = static_cast<std::uint32_t>(descBits & 0xF) * 4;
									std::vector<std::uint8_t> vertices(static_cast<std::size_t>(partition->vertexCount) * stride);
									if (stride && RayTracingSnapshot::SafeCopy(vertices.data(), buffer.rawVertexData, vertices.size())) {
										const std::uint64_t hash = SnapshotIO::Hash(vertices.data(), vertices.size());
										p["restVertexHash"] = Hex(hash);
										p["restVertexStride"] = stride;
										p["restVertexDesc"] = Hex(descBits);
										if (!a_context.meshes.contains(hash)) {
											a_context.meshes.emplace(hash, json{});
											a_context.folder->WriteLine("characters/rest_vertices.jsonl",
												json{ { "hash", Hex(hash) }, { "stride", stride }, { "vertexCount", partition->vertexCount }, { "vertexDesc", Hex(descBits) },
													{ "data", a_context.WriteBlob("characters/blobs.bin", vertices.data(), vertices.size()) } });
										}
									}
								}
							}
							parts.push_back(std::move(q));
						}
						p["partitions"] = std::move(parts);
						k["partition"] = std::move(p);
					}
					s["skin"] = std::move(k);
				}
				if (auto* dynamic = geometry->AsDynamicTriShape()) {
					const auto& d = dynamic->GetDynamicTrishapeRuntimeData();
					const std::uint32_t bytes = std::min<std::uint32_t>(d.dataSize, 16u << 20);
					std::vector<std::uint8_t> data(bytes);
					if (bytes && d.dynamicData && RayTracingSnapshot::SafeCopy(data.data(), d.dynamicData, bytes))
						s["dynamicPositions"] = json{ { "frameCount", d.frameCount }, { "data", a_context.WriteBlob("characters/blobs.bin", data.data(), data.size()) } };
				}
				a_context.folder->WriteLine("characters/shapes.jsonl", s);
			};
			for (const auto& shape : a_actor.shapes)
				if (shape)
					writeShape(*shape, false);
			for (const auto& shape : a_actor.retiringShapes)
				if (shape)
					writeShape(*shape, true);
		};
		for (const auto& actor : actors_)
			if (actor)
				writeActor(*actor, false);
		for (const auto& actor : retiring_)
			if (actor)
				writeActor(*actor, true);
		std::uint32_t skippedCount = 0;
		for (const auto& [geometry, note] : shapeNotes_) {
			++skippedCount;
			a_context.folder->WriteLine("characters/skipped.jsonl", json{ { "geometry", Address(geometry) }, { "refFormID", Hex(note.formID) }, { "shape", note.shape }, { "why", note.why } });
		}
		for (const char* name : { "characters/actors.jsonl", "characters/shapes.jsonl", "characters/skipped.jsonl", "characters/rest_vertices.jsonl" })
			a_context.folder->Close(name);
		return json{ { "actors", actorCount }, { "shapes", shapeCount }, { "skinnedShapes", skinned }, { "skippedShapes", skippedCount }, { "skinFrameReference", skinReference },
			{ "config", { { "physics", physics_ }, { "hair", hair_ }, { "alpha", alpha_ }, { "firstPersonPlayer", firstPersonPlayer_ }, { "dropTiny", dropTiny_ },
							{ "skipOverlays", skipOverlays_ }, { "bodyOnlyDistance", bodyOnlyDistance_ } } } };
	}
}

namespace RayTracingPointLights
{
	json Selector::SnapshotJson(std::uint32_t a_frame) const
	{
		json slots = json::array();
		for (std::uint32_t i = 0; i < kMaxSources; ++i) {
			const auto& s = slots_[i];
			if (!s.live)
				continue;
			slots.push_back(json{ { "slot", i }, { "pos", Vec3(s.pos) }, { "kind", s.kind }, { "strength", s.strength }, { "fading", s.fading }, { "group", s.groupId },
				{ "carrier", s.carrier }, { "motion", motion_[i] }, { "beam", Address(slotBeams_[i]) } });
		}
		json lights = json::array();
		for (const auto& [light, h] : history_) {
			json l;
			l["light"] = Address(light);
			// The census id only for a light seen this frame whose NiLight is still the one recorded (an old key may point at freed memory).
			const void* niLight = nullptr;
			if (h.seen == a_frame && RayTracingSnapshot::SafeCopy(&niLight, reinterpret_cast<const std::uint8_t*>(light) + 0x48, sizeof(niLight)) && niLight && niLight == h.niLight)
				l["stableId"] = Hex(Util::LightCensus::StableIdOf(const_cast<RE::BSLight*>(light)));
			else
				l["stableId"] = nullptr;
			l["niLight"] = Address(h.niLight);
			l["seen"] = h.seen;
			l["smoothedIntensity"] = h.intensity;
			l["smoothedRadius"] = h.radius;
			l["peakRadius"] = h.peakRadius;
			l["peakIntensity"] = h.peakIntensity;
			if (h.steadyValid)
				l["steadyPosition"] = Vec3(h.steady);
			l["group"] = h.groupId;
			l["tagged"] = h.tagged;
			l["lastTag"] = h.lastTag;
			if (h.aimFrame)
				l["aim"] = Vec3(h.aim);
			lights.push_back(std::move(l));
		}
		json tags = json::array();
		for (const auto& [light, tag] : tags_)
			tags.push_back(json{ { "light", Address(light) }, { "tag", tag } });
		return json{ { "note", "diagnostic only: this frame's RT selection, not a raw input" }, { "published", published_ }, { "slots", slots }, { "lights", lights },
			{ "tags", tags } };
	}
}

namespace RayTracingPointLights
{
	namespace
	{
		struct Blob
		{
			std::vector<std::uint8_t>& out;
			template <class T>
			void Pod(const T& a_value)
			{
				static_assert(std::is_trivially_copyable_v<T>);
				const auto* p = reinterpret_cast<const std::uint8_t*>(&a_value);
				out.insert(out.end(), p, p + sizeof(T));
			}
			void Ptr(const void* a_pointer) { Pod(static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(a_pointer))); }
			void Tag(const char* a_tag, std::uint64_t a_count)
			{
				char tag[8]{};
				std::memcpy(tag, a_tag, std::min<std::size_t>(std::strlen(a_tag), 8));
				Pod(tag);
				Pod(a_count);
			}
		};
	}

	void Selector::StateBlob(std::vector<std::uint8_t>& o_blob, json& o_layout) const
	{
		// (54c) Every member that carries state from one selection to the next, in a fixed order; unordered maps sorted by key so two equal states
		// give equal bytes (the future "warm-up to steady state" check compares these blobs). Pointers are identities in the recording process.
		o_blob.clear();
		Blob b{ o_blob };
		json sections = json::array();
		auto mark = [&](const char* a_name, std::uint64_t a_count, std::size_t a_recordBytes, const char* a_fields) {
			sections.push_back(json{ { "name", a_name }, { "offset", o_blob.size() }, { "count", a_count }, { "recordBytes", a_recordBytes }, { "fields", a_fields } });
			b.Tag(a_name, a_count);
		};
		mark("slots", kMaxSources, 0,
			"per slot: live u8, pos 3xf64, freedFrame u32, kind u8, strength f32, fading u8, noFade u8, groupId u32, frozen GpuSource (64 B), frozenCamera 3xf64, "
			"frozenFill u8, frozenEmitter u8, tags count u64 + (light ptr u64, tag u32, serial u32) each, fresh u8, inherit u8, glideFrom / shown / moved 3xf64 each, "
			"carrier u8, carrierTarget u32, holders u32, fadeOut u8, sent f32, gen u32, frozenBoxed u8, frozenBoxLo / Hi 3xf64");
		for (const auto& s : slots_) {
			b.Pod<std::uint8_t>(s.live);
			b.Pod(s.pos);
			b.Pod(s.freedFrame);
			b.Pod(s.kind);
			b.Pod(s.strength);
			b.Pod<std::uint8_t>(s.fading);
			b.Pod<std::uint8_t>(s.noFade);
			b.Pod(s.groupId);
			b.Pod(s.frozen);
			b.Pod(s.frozenCamera);
			b.Pod(s.frozenFill);
			b.Pod<std::uint8_t>(s.frozenEmitter);
			b.Pod<std::uint64_t>(s.tags.size());
			for (const auto& t : s.tags) {
				b.Ptr(t.light);
				b.Pod(t.tag);
				b.Pod(t.serial);
			}
			b.Pod<std::uint8_t>(s.fresh);
			b.Pod<std::uint8_t>(s.inherit);
			b.Pod(s.glideFrom);
			b.Pod(s.shown);
			b.Pod(s.moved);
			b.Pod<std::uint8_t>(s.carrier);
			b.Pod(s.carrierTarget);
			b.Pod(s.holders);
			b.Pod<std::uint8_t>(s.fadeOut);
			b.Pod(s.sent);
			b.Pod(s.gen);
			b.Pod<std::uint8_t>(s.frozenBoxed);
			b.Pod(s.frozenBoxLo);
			b.Pod(s.frozenBoxHi);
		}
		mark("motion", kMaxSources, 1, "per slot u8");
		b.Pod(motion_);
		mark("beams", kMaxSources, 8, "per slot: window beam light ptr u64");
		for (const auto* l : slotBeams_)
			b.Ptr(l);
		mark("tags", tags_.size(), 12, "light ptr u64, tag u32 (sorted by pointer)");
		for (const auto& [l, t] : tags_) {
			b.Ptr(l);
			b.Pod(t);
		}
		// (54c review) Field by field (no padding bytes in the blob: equal states give equal bytes); bools u8, pointers u64.
		auto history1 = [&](const History& h) {
			b.Ptr(h.niLight);
			b.Pod(h.seen);
			b.Pod(h.intensity);
			b.Pod(h.radius);
			b.Pod(h.frame);
			b.Pod<std::uint8_t>(h.tagged ? 1 : 0);
			b.Pod(h.peakRadius);
			b.Pod(h.peakIntensity);
			b.Pod(h.peakClock);
			b.Pod(h.peakUpdated);
			b.Pod<std::uint8_t>(h.steadyValid ? 1 : 0);
			b.Pod<std::uint8_t>(h.steadyParent ? 1 : 0);
			b.Pod(h.steadyFrame);
			b.Pod(h.steady);
			b.Pod(h.groupId);
			b.Pod(h.groupFrame);
			b.Ptr(h.anchor);
			b.Pod(h.anchorFrame);
			b.Pod(h.aim);
			b.Pod(h.aimFrame);
			b.Ptr(h.fillAnchor);
			b.Pod(h.fillAnchorFrame);
			b.Pod(h.fillEmitter);
			b.Pod(h.fillEmitterFrame);
			b.Ptr(h.giveFire[0]);
			b.Ptr(h.giveFire[1]);
			b.Pod(h.giveW);
			b.Pod(h.giveFrame);
			b.Pod(h.giveEff);
			b.Pod(h.giveEffDisc);
			b.Pod(h.giveShown);
			b.Pod(h.giveEffSlot);
			b.Pod(h.giveEffGen);
			b.Pod(h.giveEffFrame);
			b.Pod(h.giveJoinSlot);
			b.Pod(h.giveJoinGen);
			b.Ptr(h.giveRecent[0]);
			b.Ptr(h.giveRecent[1]);
			b.Pod(h.giveRecentClock);
			b.Pod(h.prevSeen);
			b.Pod(h.farLevel);
			b.Pod(h.shown);
			b.Pod(h.shownFrame);
			b.Pod(h.shownPos);
			b.Pod(h.serial);
			b.Pod(h.lastPos);
			b.Pod<std::uint8_t>(h.lastPosValid ? 1 : 0);
			b.Pod(h.readSlot);
			b.Pod(h.readFrame);
			b.Pod(h.readGen);
			b.Pod(h.prevPos);
			b.Pod(h.prevPosFrame);
			b.Pod(h.shownClock);
			b.Pod(h.candFrame);
			b.Pod(h.candGroup);
			b.Pod<std::uint8_t>(h.fadeEligible ? 1 : 0);
			b.Pod(h.lastTag);
			b.Pod(h.windowStrong);
		};
		std::vector<std::pair<std::uintptr_t, const History*>> history;
		history.reserve(history_.size());
		for (const auto& [l, h] : history_)
			history.emplace_back(reinterpret_cast<std::uintptr_t>(l), &h);
		std::sort(history.begin(), history.end(), [](const auto& a, const auto& c) { return a.first < c.first; });
		mark("history", history.size(), 0,
			"light ptr u64, then Selector::History field by field in this order (arrays whole, natural sizes): niLight ptr, seen, intensity, radius, frame, tagged u8, peakRadius, peakIntensity, peakClock, peakUpdated, steadyValid u8, steadyParent u8, steadyFrame, steady, groupId, groupFrame, anchor ptr, anchorFrame, aim, aimFrame, fillAnchor ptr, fillAnchorFrame, fillEmitter, fillEmitterFrame, giveFire 2xptr, giveW, giveFrame, giveEff, giveEffDisc, giveShown, giveEffSlot, giveEffGen, giveEffFrame, giveJoinSlot, giveJoinGen, giveRecent 2xptr, giveRecentClock, prevSeen, farLevel, shown, shownFrame, shownPos, serial, lastPos, lastPosValid u8, readSlot, readFrame, readGen, prevPos, prevPosFrame, shownClock, candFrame, candGroup, fadeEligible u8, lastTag, windowStrong");
		for (const auto& [l, h] : history) {
			b.Pod<std::uint64_t>(l);
			history1(*h);
		}
		std::vector<std::pair<std::uint32_t, const GroupMemory*>> groups;
		for (const auto& [id, g] : groupMemory_)
			groups.emplace_back(id, &g);
		std::sort(groups.begin(), groups.end(), [](const auto& a, const auto& c) { return a.first < c.first; });
		mark("groups", groups.size(), 58, "group id u32, centre 3xf64, representative ptr u64, slot u32, frame u32, owner u32, kind u8, fill u8, capClock f64");
		for (const auto& [id, g] : groups) {
			b.Pod(id);
			b.Pod(g->centre);
			b.Ptr(g->representative);
			b.Pod(g->slot);
			b.Pod(g->frame);
			b.Pod(g->owner);
			b.Pod(g->kind);
			b.Pod<std::uint8_t>(g->fill ? 1 : 0);
			b.Pod(g->capClock);
		}
		mark("fill", kMaxSources, 1, "per slot emitter fill u8");
		b.Pod(fillEmitter_);
		mark("clocks", 1, 0, "lastSelectQpc i64, clock f64, frameClock 4096 x (frame u32, pad, clock f64), nextGroupId u32, nextSerial u32, nextSlotGen u32");
		b.Pod(lastSelectQpc_);
		b.Pod(clock_);
		for (const auto& [frame, clock] : frameClock_) {
			b.Pod(frame);
			b.Pod<std::uint32_t>(0);
			b.Pod(clock);
		}
		b.Pod(nextGroupId_);
		b.Pod(nextSerial_);
		b.Pod(nextSlotGen_);
		std::vector<std::pair<std::pair<std::uintptr_t, std::uintptr_t>, const PairEntry*>> pairs;
		for (const auto& [k, e] : pairs_)
			pairs.push_back({ { reinterpret_cast<std::uintptr_t>(k.a), reinterpret_cast<std::uintptr_t>(k.b) }, &e });
		std::sort(pairs.begin(), pairs.end(), [](const auto& a, const auto& c) { return a.first < c.first; });
		mark("pairs", pairs.size(), 93, "light a ptr u64, light b ptr u64, pa 3xf64, pb 3xf64, state u8, token u32, requestClock f64, resultClock f64, usedClock f64 (sorted by key)");
		for (const auto& [k, e] : pairs) {
			b.Pod<std::uint64_t>(k.first);
			b.Pod<std::uint64_t>(k.second);
			b.Pod(e->pa);
			b.Pod(e->pb);
			b.Pod(e->state);
			b.Pod(e->token);
			b.Pod(e->requestClock);
			b.Pod(e->resultClock);
			b.Pod(e->usedClock);
		}
		std::vector<std::pair<std::uint32_t, PairKey>> tokens(pairTokens_.begin(), pairTokens_.end());
		std::sort(tokens.begin(), tokens.end(), [](const auto& a, const auto& c) { return a.first < c.first; });
		mark("tokens", tokens.size(), 20, "token u32, light a ptr u64, light b ptr u64 (sorted by token)");
		for (const auto& [t, k] : tokens) {
			b.Pod(t);
			b.Ptr(k.a);
			b.Ptr(k.b);
		}
		mark("requests", pairRequests_.size(), 60, "token u32, pa 3xf64, pb 3xf64, ca f32, cb f32 (in order)");
		for (const auto& r : pairRequests_) {
			b.Pod(r.token);
			b.Pod(r.pa);
			b.Pod(r.pb);
			b.Pod(r.ca);
			b.Pod(r.cb);
		}
		mark("pairmisc", 1, 0, "nextPairToken u32, pairSceneKey u64, pairCamera 3xf64");
		b.Pod(nextPairToken_);
		b.Pod(pairSceneKey_);
		b.Pod(pairCamera_);
		mark("decision", decisions_.size(), 10, "light ptr u64, decision u16 (sorted by pointer)");
		for (const auto& [l, d] : decisions_) {
			b.Ptr(l);
			b.Pod(d);
		}
		mark("misc", 1, 0, "emitterSlots u64, published u8");
		b.Pod(emitterSlots_);
		b.Pod<std::uint8_t>(published_);
		o_layout = json{ { "format", "Selector state blob v2 (54c review: every record field by field, no padding): sections, each an 8-byte tag + u64 count, then the records" }, { "bytes", o_blob.size() },
			{ "fnv1a64", SnapshotIO::Hex(SnapshotIO::Hash(o_blob.data(), o_blob.size())) }, { "sections", sections },
			{ "notInBlob", "the per-frame outputs rebuilt each selection (maskEntries, reach, slotLabels, stats): not carried to the next frame" } };
	}
}

namespace RayTracingScene
{
	json Scene::ChunkMembership() const
	{
		auto shapeJson = [](const ObjectShape& a_s) {
			json s{ { "blas", a_s.blas }, { "ready", a_s.ready }, { "shown", a_s.shown }, { "twoSided", a_s.twoSided }, { "alpha", a_s.alpha }, { "foliage", a_s.foliage },
				{ "material", a_s.material } };
			if (a_s.alpha)
				s["alphaTexture"] = a_s.texture, s["alphaInfo"] = a_s.info;
			if (a_s.windBlas != RayTracingRT::kInvalidBlas)
				s["windBlas"] = a_s.windBlas, s["windReady"] = a_s.windReady;
			if (auto* g = a_s.geometry.get())
				s["geometry"] = std::format("{:X}", reinterpret_cast<std::uintptr_t>(g)), s["name"] = g->name.c_str();
			return s;
		};
		json cells = json::array();
		for (const auto& c : cells_) {
			json chunks = json::array();
			for (std::size_t i = 0; i < c->blas.size(); ++i) {
				json shapes = json::array();
				if (i < c->chunkGeometries.size())
					for (const auto g : c->chunkGeometries[i])
						shapes.push_back(g);
				chunks.push_back(json{ { "blas", c->blas[i] }, { "twoSided", i < c->chunkTwoSided.size() ? c->chunkTwoSided[i] : 0 }, { "geometryIndices", shapes } });
			}
			json alpha = json::array();
			for (const auto& s : c->alphaShapes)
				alpha.push_back(shapeJson(s));
			json geometries = json::array();
			for (const auto& g : c->geometries)
				geometries.push_back(g ? json{ { "address", std::format("{:X}", reinterpret_cast<std::uintptr_t>(g.get())) }, { "name", g->name.c_str() } } : json());
			cells.push_back(json{ { "formID", std::format("{:08X}", c->formID) }, { "x", c->x }, { "y", c->y }, { "interior", c->interior }, { "spatial", c->spatial },
				{ "shown", c->shown }, { "replaces", c->replaces }, { "replacing", c->replacing }, { "chunks", chunks }, { "alphaShapes", alpha }, { "geometries", geometries },
				{ "terrainBlas", c->terrainBlas }, { "materials", c->materials } });
		}
		json objects = json::array();
		for (const auto& o : objects_) {
			json shapes = json::array();
			for (const auto& s : o->shapes)
				shapes.push_back(shapeJson(s));
			objects.push_back(json{ { "ref", o->ref ? std::format("{:08X}", o->ref->GetFormID()) : std::string() }, { "kind", static_cast<int>(o->kind) }, { "shapes", shapes } });
		}
		return json{ { "note", "scene order = TLAS instance order source (RayTracing writes instances cell by cell, then objects)" }, { "cells", cells }, { "objects", objects } };
	}
}
