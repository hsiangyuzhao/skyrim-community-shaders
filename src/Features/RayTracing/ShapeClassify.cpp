// (S1.1b) Per-shape records: the legacy rules (moved unchanged from Characters.cpp / Scene.cpp) and the data-driven rules (spec-s11 section 3,
// s11-definitions S11.7). Engine-free: compiled into the plugin and into tools\screplay.
#include "ShapeClassify.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <string_view>

namespace RayTracingShapeClass
{
	namespace
	{
		std::string Lower(std::string_view a_text)
		{
			std::string s(a_text);
			for (auto& c : s)
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			return s;
		}
	}

	bool ContainsHair(const char* a_name)
	{
		if (!a_name)
			return false;
		std::string_view name(a_name);
		for (std::size_t i = 0; i + 4 <= name.size(); ++i) {
			if ((name[i] | 0x20) == 'h' && (name[i + 1] | 0x20) == 'a' && (name[i + 2] | 0x20) == 'i' && (name[i + 3] | 0x20) == 'r')
				return true;
		}
		return false;
	}

	bool HasVegetationWord(const char* a_text)
	{
		if (!a_text || !*a_text)
			return false;
		static constexpr std::string_view kWords[] = { "plant", "tree", "bush", "shrub", "fern", "leaf", "leaves", "ivy", "vine", "flower", "grass",
			"hedge", "branch", "foliage", "moss", "reed", "weed", "thistle", "sapling", "bramble", "juniper", "lavender", "heather", "cattail",
			"creeper", "frond", "twig", "nirnroot", "deathbell", "mountainflower", "snowberr", "blisterwort", "canis", "elves ear", "tundra" };
		char lower[512];
		std::size_t n = 0;
		for (; a_text[n] && n + 1 < sizeof(lower); ++n)
			lower[n] = static_cast<char>(std::tolower(static_cast<unsigned char>(a_text[n])));
		const std::string_view text(lower, n);
		for (const auto word : kWords) {
			for (std::size_t at = text.find(word); at != std::string_view::npos; at = text.find(word, at + 1)) {
				// "street", "ravine": not plants.
				if (word == "tree" && at > 0 && text[at - 1] == 's')
					continue;
				if (word == "vine" && at > 0 && text[at - 1] == 'a')
					continue;
				return true;
			}
		}
		return false;
	}

	int LegacyHairKind(const CharacterFacts& a_facts)
	{
		if (IsHairMaterial(a_facts.materialFeature))  // (A2) the one material class
			return 1;
		if (ContainsHair(a_facts.name.c_str()))
			return 2;
		// (47g) The texture-path match is ignored for an invisible helper (material alpha 0). The path is read into 512 bytes (truncated).
		if (!a_facts.invisibleHelper) {
			const std::string path = a_facts.diffusePath.substr(0, 511);
			if (ContainsHair(path.c_str()))
				return 2;
		}
		return 0;
	}

	bool LegacyTinyFace(const CharacterFacts& a_facts, bool a_lashes)
	{
		if (!(a_facts.boundRadius > 0.0f) || a_facts.boundRadius > 8.0f)
			return false;
		if (!a_facts.underFaceGen)
			return false;
		if (a_facts.name.empty())
			return false;
		const std::string name = Lower(a_facts.name);
		for (const char* key : { "eyes", "brow", "mouth", "teeth", "tongue" })
			if (name.find(key) != std::string::npos)
				return true;
		// (49h) "Eyelashes" does not contain "eyes" (with Hair: Ignore Faint Strands in RT on).
		if (a_lashes && name.find("lash") != std::string::npos)
			return true;
		return false;
	}

	std::uint8_t LegacyPartClass(const CharacterFacts& a_facts, bool a_hair, bool a_physics)
	{
		if (a_hair)
			return kPartHair;
		if (a_physics)
			return kPartPhysics;
		switch (a_facts.headPartType) {
		case kHeadFace:
		case kHeadScar:
			return kPartHead;
		case kHeadEyes:
			return kPartEyes;
		case kHeadHair:
			return kPartHair;
		case kHeadEyebrows:
		case kHeadFacialHair:
			return kPartBrows;
		default:
			break;
		}
		const std::string name = Lower(a_facts.name);
		auto has = [&](const char* a_key) { return name.find(a_key) != std::string::npos; };
		const bool underFace = a_facts.underFaceGen;
		if (underFace || has("head") || has("face")) {
			if (has("eyes") || has("eyeball"))
				return kPartEyes;
			if (has("brow") || has("lash") || has("beard") || has("mustache") || has("moustache") || has("goatee") || has("sideburn"))
				return kPartBrows;
			if (underFace || has("head"))
				return kPartHead;
		}
		if (has("hand") && !has("glove") && !has("gauntlet"))
			return kPartHands;
		if (IsSkinMaterial(a_facts.materialFeature))  // (A2) the one skin class: a tinted body (RGB tint) or a FaceGen head
			return a_facts.materialFeature == kFeatureFaceGenRGBTint ? kPartBody : kPartHead;
		if (has("body") && !has("armor") && !has("armour") && !has("cloth"))
			return kPartBody;
		return kPartClothing;
	}

	bool LegacyVegetation(const WorldFacts& a_facts)
	{
		if (a_facts.lighting && (a_facts.shaderFlags & kShaderTreeAnim))
			return true;
		// The owning reference: trees, flora and grass are plants whatever their textures say.
		if (a_facts.ownerFound) {
			const auto type = a_facts.ownerBaseType;
			if (type == kFormTree || type == kFormFlora || type == kFormGrass)
				return true;
			if (HasVegetationWord(a_facts.ownerModel.c_str()))
				return true;
		}
		if (HasVegetationWord(a_facts.name.c_str()))
			return true;
		return a_facts.lighting && a_facts.diffusePathRead && HasVegetationWord(a_facts.diffusePath.substr(0, 511).c_str());
	}

	bool LegacyWindowMaskPath(const WorldFacts& a_facts)
	{
		if (!a_facts.lighting || !a_facts.diffusePathRead)
			return false;
		std::string path = a_facts.diffusePath.substr(0, 511);
		for (auto& c : path)
			c = c == '/' ? '\\' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		const std::string_view text(path);
		return text.starts_with("textures\\masks\\") || text.find("\\textures\\masks\\") != std::string_view::npos || text.starts_with("masks\\");
	}

	namespace
	{
		/// The head-part type the data rules read (CharacterFacts::headPartTypeData).
		int DataHeadPartType(const CharacterFacts& a_facts) { return a_facts.headPartTypeData == kSameAsLegacy ? a_facts.headPartType : a_facts.headPartTypeData; }
	}

	void FillCharacterFacts(const CharacterFacts& a_facts, ShapeRecord& io_record)
	{
		io_record.name = a_facts.name;
		io_record.shaderFlags = a_facts.shaderFlags;
		io_record.materialFeature = static_cast<std::int8_t>(a_facts.materialFeature);
		io_record.materialAlpha = a_facts.materialAlpha;
		io_record.alphaTest = a_facts.alphaTest;
		io_record.alphaBlend = a_facts.alphaBlend;
		io_record.alphaFunc = a_facts.alphaFunc;
		io_record.alphaThreshold = a_facts.alphaThreshold;
		io_record.physics = a_facts.physics;
		io_record.headPartType = static_cast<std::int8_t>(DataHeadPartType(a_facts));  // the data rules' lookup
		io_record.bipedSlot = static_cast<std::int8_t>(a_facts.bipedSlot);
		io_record.itemFormID = a_facts.itemFormID;
		io_record.addonFormID = a_facts.addonFormID;
		io_record.itemFormType = static_cast<std::int16_t>(a_facts.itemFormType);
		io_record.isSkinItem = a_facts.isSkinItem;
		io_record.ownerRole = a_facts.ownerRole;
	}

	void FillWorldFacts(const WorldFacts& a_facts, ShapeRecord& io_record)
	{
		io_record.name = a_facts.name;
		io_record.shaderFlags = a_facts.shaderFlags;
		io_record.materialAlpha = a_facts.materialAlpha;
		io_record.alphaTest = a_facts.alphaTest;
		io_record.alphaBlend = a_facts.alphaBlend;
		io_record.alphaFunc = a_facts.alphaFunc;
		io_record.alphaThreshold = a_facts.alphaThreshold;
		io_record.baseFormType = a_facts.ownerFound ? a_facts.ownerBaseType : 0;
	}

	void ClassifyCharacter(const CharacterFacts& a_facts, ShapeRecord& io_record)
	{
		auto set = [&](DataClass a_class, Rule a_rule, Confidence a_confidence) {
			io_record.dataClass = a_class;
			io_record.dataRule = a_rule;
			io_record.confidence = a_confidence;
		};
		io_record.alphaMode = a_facts.alphaTest ? 1 : 0;
		// C0: an invisible helper (the same data as the legacy InvisibleHelper skip).
		if (a_facts.materialAlpha <= 1.0f / 255.0f)
			return set(DataClass::Helper, Rule::C0, Confidence::High);
		// C1: the hair-tint material (what the game's and Community Shaders' hair shading key on).
		if (IsHairMaterial(a_facts.materialFeature))  // (A2)
			return set(DataClass::Hair, Rule::C1, Confidence::High);
		// C2 - C4 read the head-part type first: without it nothing below can be decided in order.
		const int headPartType = DataHeadPartType(a_facts);
		if (headPartType == kNotCaptured)
			return set(DataClass::Undetermined, Rule::UHeadPart, Confidence::Undetermined);
		if (headPartType == kHeadHair)
			return set(DataClass::Hair, Rule::C2, Confidence::High);
		if (headPartType == kHeadEyes || headPartType == kHeadEyebrows || headPartType == kHeadFacialHair || headPartType == kHeadMisc)
			return set(DataClass::FaceDetail, Rule::C3, Confidence::Medium);  // D7: record-only class; kMisc covers mouth, teeth and lashes [I]
		if (headPartType == kHeadFace || headPartType == kHeadScar || IsSkinMaterial(a_facts.materialFeature))  // (A2)
			return set(DataClass::Body, Rule::C4, Confidence::High);
		if (a_facts.bipedSlot == kNotCaptured)
			return set(DataClass::Undetermined, Rule::UBiped, Confidence::Undetermined);
		if (a_facts.isSkinItem)
			return set(DataClass::Body, Rule::C4, Confidence::High);
		if (a_facts.bipedSlot >= 0) {
			// C6: an own garment (player / follower) drawn blended (ALPHA section 1: sheer garments are blended; threshold rule open).
			if ((a_facts.ownerRole == OwnerRole::Player || a_facts.ownerRole == OwnerRole::Follower) && a_facts.alphaBlend)
				return set(DataClass::SheerOwn, Rule::C6, Confidence::Medium);
			return set(DataClass::Equipment, Rule::C5, Confidence::High);
		}
		set(DataClass::Equipment, Rule::C7, Confidence::Low);  // attached by a plugin, under no biped object
	}

	void ClassifyWorld(const WorldFacts& a_facts, bool a_cutout, ShapeRecord& io_record)
	{
		auto set = [&](DataClass a_class, Rule a_rule, Confidence a_confidence) {
			io_record.dataClass = a_class;
			io_record.dataRule = a_rule;
			io_record.confidence = a_confidence;
		};
		io_record.alphaMode = a_cutout ? 1 : 0;
		if (a_facts.materialAlpha <= 1.0f / 255.0f)
			return set(DataClass::Helper, Rule::W0, Confidence::High);
		if (a_facts.land)
			return set(DataClass::Terrain, Rule::W1, Confidence::High);
		const bool treeAnim = (a_facts.shaderFlags & kShaderTreeAnim) != 0;
		if (a_facts.ownerFound && (a_facts.ownerBaseType == kFormTree || a_facts.ownerBaseType == kFormGrass))
			return set(DataClass::Foliage, Rule::W2, Confidence::High);
		if (treeAnim)
			return set(DataClass::Foliage, Rule::W2, Confidence::High);
		if (a_facts.ownerFound && a_facts.ownerBaseType == kFormFlora)
			return set(DataClass::Foliage, Rule::W2, Confidence::Medium);  // FLOR forms include coin purses
		if (a_facts.alphaTest) {
			// W3 (D4: a declared asset-path convention, not engine data): Window Shadows Ultimate masks under textures\masks\.
			if (!a_facts.diffusePathKnown)
				return set(DataClass::Undetermined, Rule::UDiffuse, Confidence::Undetermined);
			if (LegacyWindowMaskPath(a_facts))
				return set(DataClass::WsuMask, Rule::W3, Confidence::Medium);
		}
		if (a_cutout)
			return set(DataClass::WorldCutout, Rule::W4, Confidence::High);
		set(DataClass::WorldOpaque, Rule::W5, Confidence::High);
	}

	TwinTest HairTwinTest(std::uint32_t a_verticesA, std::uint32_t a_trianglesA, std::uint32_t a_bonesA, std::uint32_t a_verticesB, std::uint32_t a_trianglesB,
		std::uint32_t a_bonesB, bool a_sameBones, const float* a_samplesA, const float* a_samplesB, std::size_t a_floats, bool a_samplesValid)
	{
		if (a_verticesA != a_verticesB || a_trianglesA != a_trianglesB || a_bonesA != a_bonesB)
			return TwinTest::DifferentShape;
		if (!a_sameBones)
			return TwinTest::DifferentBones;
		if (!a_samplesValid)
			return TwinTest::DifferentSamples;
		for (std::size_t k = 0; k < a_floats; ++k)
			if (!(std::abs(a_samplesA[k] - a_samplesB[k]) <= kTwinEpsilon))
				return TwinTest::DifferentSamples;
		return TwinTest::Twins;
	}

	std::vector<TwinPair> FindHairTwins(const std::vector<TwinFacts>& a_shapes)
	{
		std::vector<TwinPair> pairs;
		std::vector<std::uint8_t> dropped(a_shapes.size(), 0);
		for (std::size_t i = 0; i < a_shapes.size(); ++i) {
			const auto& a = a_shapes[i];
			if (!a.hairPart || !a.cutout || !a.samplesValid)
				continue;
			for (std::size_t j = i + 1; j < a_shapes.size(); ++j) {
				const auto& b = a_shapes[j];
				if (!b.hairPart || !b.cutout || !b.samplesValid)
					continue;
				// (A2) the one hair-twin test; the bones are the capture's node lists
				if (HairTwinTest(a.vertices, a.triangles, a.bones, b.vertices, b.triangles, b.bones, a.boneNodes == b.boneNodes, a.samples, b.samples, kTwinSamples * 3, true) !=
					TwinTest::Twins)
					continue;
				// The dropped copy: the higher raster threshold, else the later capture.
				const bool dropA = a.threshold != b.threshold ? a.threshold > b.threshold : a.captureOrder > b.captureOrder;
				const std::size_t gone = dropA ? i : j, kept = dropA ? j : i;
				if (dropped[gone])
					continue;
				dropped[gone] = 1;
				pairs.push_back({ a_shapes[kept].index, a_shapes[gone].index });
			}
		}
		return pairs;
	}

	const char* DataClassName(DataClass a_class)
	{
		switch (a_class) {
		case DataClass::Helper: return "helper";
		case DataClass::Hair: return "hair";
		case DataClass::FaceDetail: return "face_detail";
		case DataClass::Body: return "body";
		case DataClass::Equipment: return "equipment";
		case DataClass::SheerOwn: return "sheer_own";
		case DataClass::Terrain: return "terrain";
		case DataClass::Foliage: return "foliage";
		case DataClass::WsuMask: return "wsu_mask";
		case DataClass::WorldCutout: return "world_cutout";
		case DataClass::WorldOpaque: return "world_opaque";
		default: return "undetermined";
		}
	}

	const char* RuleName(Rule a_rule)
	{
		static constexpr const char* kNames[] = { "-", "C0", "C1", "C2", "C3", "C4", "C5", "C6", "C7", "W0", "W1", "W2", "W3", "W4", "W5",
			"undetermined:not-captured(headPart)", "undetermined:not-captured(biped)", "undetermined:not-captured(diffusePath)" };
		const auto i = static_cast<std::size_t>(a_rule);
		return i < std::size(kNames) ? kNames[i] : "?";
	}

	const char* ConfidenceName(Confidence a_confidence)
	{
		switch (a_confidence) {
		case Confidence::High: return "high";
		case Confidence::Medium: return "medium";
		case Confidence::Low: return "low";
		default: return "undetermined";
		}
	}

	const char* KindName(Kind a_kind)
	{
		switch (a_kind) {
		case Kind::ChunkMember: return "chunkMember";
		case Kind::Object: return "object";
		case Kind::AlphaObject: return "alphaObject";
		case Kind::Terrain: return "terrain";
		default: return "character";
		}
	}

	const char* PartClassName(std::uint8_t a_partClass)
	{
		switch (a_partClass) {
		case kPartBody: return "body";
		case kPartHead: return "head";
		case kPartHair: return "hair";
		case kPartEyes: return "eyes";
		case kPartBrows: return "brows";
		case kPartHands: return "hands";
		case kPartClothing: return "clothing";
		case kPartPhysics: return "physics";
		default: return "none";
		}
	}

	std::string LegacySummary(const ShapeRecord& a_record)
	{
		if (a_record.kind == Kind::Character) {
			if (a_record.legacyHairKind != 0)
				return a_record.legacyHairKind == 1 ? "hair (tint)" : "hair (word)";
			if (a_record.legacyTinyFace)
				return "tiny face";
			return PartClassName(a_record.legacyPartClass);
		}
		if (a_record.kind == Kind::Terrain)
			return "terrain";
		if (a_record.legacyVegetation)
			return "vegetation";
		if (a_record.legacyWindowMask)
			return "window mask";
		return a_record.kind == Kind::AlphaObject || a_record.legacyBlendTraced ? "cut-out" : "opaque";
	}

	std::vector<const char*> Disagreements(const ShapeRecord& a_record)
	{
		std::vector<const char*> out;
		if (a_record.dataClass == DataClass::Undetermined)
			return out;
		const bool hair = a_record.dataClass == DataClass::Hair;
		if (a_record.kind == Kind::Character) {
			if (hair != (a_record.legacyHairKind != 0))
				out.push_back("hair");
			if (hair != (a_record.legacyPartClass == kPartHair))
				out.push_back("partClassHair");
			// (S1.2 review S5) Face detail is not compared: with Drop Tiny Face Parts on the legacy tiny-face rule is decided only for the shapes
			// it drops (no record), so a kept face-detail shape (beards, ...) always "differs". Recorded per record (dataClass, legacyTinyFace),
			// not counted, until an R-package uses it.
			return out;
		}
		// World: foliage for cut-out shapes, the window mask for every shape.
		if (a_record.alphaMode != 0 && (a_record.dataClass == DataClass::Foliage) != a_record.legacyVegetation)
			out.push_back("foliage");
		if ((a_record.dataClass == DataClass::WsuMask) != a_record.legacyWindowMask)
			out.push_back("wsuMask");
		return out;
	}
}
