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
			};
			std::vector<Item> stack{ { root, 0, nullptr } };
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
					for (std::int32_t i = static_cast<std::int32_t>(children.size()) - 1; i >= 0; --i) {
						const char* reason = childReason;
						if (!reason && active >= 0 && i != active)
							reason = "inactive child of a switch node";
						stack.push_back({ children[static_cast<std::uint16_t>(i)].get(), item.depth + 1, reason });
					}
					continue;
				}
				auto* geometry = item.object->AsGeometry();
				if (!geometry)
					continue;
				++shapes;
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
		json reasons = json::object();
		for (const auto& [reason, count] : skipped)
			reasons[reason] = count;
		a_context.folder->WriteJson("geometry/terrain_summary.json", json{ { "cells", terrainCells }, { "inRtTerrain", terrainInRt }, { "terrainSwitch", terrain_ } });
		return json{ { "references", refs.size() }, { "terrainCells", terrainCells }, { "terrainInRt", terrainInRt }, { "terrainSwitch", terrain_ }, { "referencesWithout3D", no3D }, { "shapes", shapes }, { "accepted", accepted }, { "inRtScene", captured },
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
				s["partClass"] = a_shape.partClass;
				s["physics"] = a_shape.physics;
				s["hair"] = a_shape.hair;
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
						p["numPartitions"] = partition->numPartitions;
						p["vertexCount"] = partition->vertexCount;
						json parts = json::array();
						for (std::uint32_t i = 0; i < partition->numPartitions && i < 64; ++i) {
							RE::NiSkinPartition::Partition part{};
							if (!RayTracingSnapshot::SafeCopy(&part, &partition->partitions[i], sizeof(part)))
								break;
							json q{ { "vertices", part.vertices }, { "triangles", part.triangles }, { "numBones", part.numBones }, { "bonesPerVertex", part.bonesPerVertex } };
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
