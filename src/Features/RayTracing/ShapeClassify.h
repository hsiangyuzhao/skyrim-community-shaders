#pragma once
// (S1.1b) Per-shape records with a data-driven class next to a legacy column (specs\spec-s11.md section 2 - section 5, tools\screfrender\s11-definitions.md
// S11.7). Engine-free: compiled into the plugin and into tools\screplay. The plugin reads the engine into the facts below (Characters.cpp,
// Scene.cpp); screplay reads them from a scene snapshot. The legacy functions are today's rules, moved here unchanged (HairKind, TinyFacePart,
// PartClassOf, IsVegetation's word / form-type rule, IsWindowMask's path rule): every consumer reads the legacy column, so nothing traced
// changes. The data-driven class and the twin relation are recorded only (not consumed in S1.1).

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace RayTracingShapeClass
{
	enum class Kind : std::uint8_t
	{
		ChunkMember = 0,
		Object = 1,
		AlphaObject = 2,
		Terrain = 3,
		Character = 4,
	};

	enum class DataClass : std::uint8_t
	{
		Undetermined = 0,
		Helper,
		Hair,
		FaceDetail,  // record-only class (coordinator D7)
		Body,
		Equipment,
		SheerOwn,
		Terrain,
		Foliage,
		WsuMask,
		WorldCutout,
		WorldOpaque,
	};

	/// The rule that decided (spec section 3); U* = undetermined because an input is missing.
	enum class Rule : std::uint8_t
	{
		None = 0,
		C0,
		C1,
		C2,
		C3,
		C4,
		C5,
		C6,
		C7,
		W0,
		W1,
		W2,
		W3,
		W4,
		W5,
		UHeadPart,   // undetermined:not-captured(headPart): C2 / C3 / C4 need the head-part type
		UBiped,      // undetermined:not-captured(biped): C4 - C7 need the biped object
		UDiffuse,    // undetermined:not-captured(diffusePath): W3 needs the texture path of a cut-out
	};

	enum class Confidence : std::uint8_t
	{
		Undetermined = 0,
		Low,
		Medium,
		High,
	};

	enum class OwnerRole : std::uint8_t
	{
		None = 0,
		Player,
		Follower,
		Other,
	};

	enum class TwinRole : std::uint8_t
	{
		None = 0,
		Keep,
		Drop,
	};

	// Engine constants the rules use (s11-definitions S11.7; values checked against CommonLibSSE).
	inline constexpr int kFeatureFaceGen = 4, kFeatureFaceGenRGBTint = 5, kFeatureHairTint = 6;
	inline constexpr int kHeadMisc = 0, kHeadFace = 1, kHeadEyes = 2, kHeadHair = 3, kHeadFacialHair = 4, kHeadScar = 5, kHeadEyebrows = 6;
	/// (S1.2 review S2) The head-part types LegacyPartClass's switch decides (face, scar, eyes, hair, eyebrows, facial hair): the FaceGen walk
	/// it falls through to is not needed for them.
	[[nodiscard]] constexpr bool LegacyHeadPartDecides(int a_type) { return a_type >= kHeadFace && a_type <= kHeadEyebrows; }
	inline constexpr std::uint8_t kFormGrass = 37, kFormTree = 38, kFormFlora = 39;
	inline constexpr std::uint64_t kShaderTreeAnim = 1ull << 61;
	inline constexpr int kNotCaptured = -2;  // a fact the snapshot does not record (old captures)
	inline constexpr int kSameAsLegacy = -3;  // CharacterFacts::headPartTypeData: the legacy lookup's value

	// RayProbe::PartClass values the legacy part class returns (RayProbe.h).
	inline constexpr std::uint8_t kPartBody = 1, kPartHead = 2, kPartHair = 3, kPartEyes = 4, kPartBrows = 5, kPartHands = 6, kPartClothing = 7, kPartPhysics = 8;

	/// What a character shape's legacy and data rules read.
	struct CharacterFacts
	{
		std::string name;              // the geometry's name ("" when null)
		std::string diffusePath;       // the diffuse texture's name, as HairKind reads it ("" when unreadable)
		bool diffusePathKnown = true;  // false: not in the snapshot (old captures, opaque shapes)
		int materialFeature = 0;       // BSShaderMaterial::Feature (kNone 0 when unreadable)
		float materialAlpha = 1.0f;    // NIF material alpha
		bool invisibleHelper = false;  // InvisibleHelper (material alpha <= 1/255; false when unreadable)
		bool underFaceGen = false;     // a BSFaceGenNiNode among the first 3 parents
		float boundRadius = 0.0f;      // world bound radius
		bool physics = false;          // HDT extra data on the chain up to the actor's root (IsPhysicsPart)
		bool physicsKnown = true;      // false: substituted (old captures)
		int headPartType = -1;         // BGSHeadPart type whose editor ID is the shape name, the NPC's own list (PartClassOf's lookup); -1 none; kNotCaptured
		// (S1.1 review) The data rules' head-part type: the NPC's own list, then its race's default head parts for its sex (eyes, brows and hair
		// of NPCs without overrides). kSameAsLegacy = headPartType (screplay: the snapshot records one lookup). The editor ID == shape name join
		// is FaceGen's asset naming convention (a declared convention rule, like W3 / D4; s11-definitions amendment 8), not engine data.
		int headPartTypeData = kSameAsLegacy;
		int bipedSlot = -1;            // BIPED_OBJECTS index of the part clone the shape hangs under; -1 none; kNotCaptured
		std::uint32_t itemFormID = 0, addonFormID = 0;
		int itemFormType = -1;
		bool isSkinItem = false;
		bool alphaTest = false, alphaBlend = false;
		std::uint8_t alphaFunc = 0, alphaThreshold = 0;
		std::uint64_t shaderFlags = 0;
		OwnerRole ownerRole = OwnerRole::None;
	};

	/// What a world shape's legacy and data rules read.
	struct WorldFacts
	{
		std::string name;              // geometry name
		std::string ownerModel;        // the owning reference's base model path (the first node up the chain with an owner)
		bool ownerFound = false;       // a node with an owner reference and a base object was found
		std::uint8_t ownerBaseType = 0;  // its base form type (RE::FormType)
		std::string diffusePath;       // ReadDiffusePath
		bool diffusePathRead = false;  // ReadDiffusePath succeeded (a Lighting shader with a named diffuse texture)
		bool diffusePathKnown = true;  // false: not in the snapshot (old captures, opaque shapes)
		bool lighting = false;         // drawn with the Lighting shader
		std::uint64_t shaderFlags = 0;
		float materialAlpha = 1.0f;
		bool alphaTest = false, alphaBlend = false;
		std::uint8_t alphaFunc = 0, alphaThreshold = 0;
		bool land = false;             // a landscape quadrant
	};

	/// One captured shape. Identity and the legacy column are filled by the capture; the class facts and the classification below by Classify*
	/// (S1.1 review SF1: world records and the character class facts are completed outside the deadline-bound capture loops, see `pending`).
	/// (S1.1 review SF8) No Backend handles: they have one owner, the Shape the record belongs to (Characters::Shape, Scene's ObjectShape /
	/// cell chunk), and are reached through it (spec-s11 section 2.1 as amended).
	struct ShapeRecord
	{
		// Identity
		std::uint32_t recordId = 0;
		Kind kind = Kind::Object;
		std::uint64_t geometryId = 0;  // BSGeometry address (game) / the snapshot's "geometry" (replay)
		std::uint32_t refFormID = 0, baseFormID = 0;
		std::uint8_t baseFormType = 0;
		std::uint32_t ownerSerial = 0, ownerKey = 0;
		OwnerRole ownerRole = OwnerRole::None;
		std::string name;
		// (S1.1 review SF1) True until the class facts are read and the record classified (plugin: on demand, outside the capture loops).
		bool pending = false;
		// (S1.1 review SF2) World cut-outs: the foliage value the accept decision computed (what the caster filter consumes); the self-check
		// compares legacyVegetation with it.
		bool acceptFoliage = false;
		// (S1.2 review S6) The owner seen at capture (plugin only; addresses, never dereferenced from here): world shapes the reference whose 3D
		// was walked and that 3D root (land quadrants: none), characters the actor's reference and 3D root. A record whose reference has another
		// 3D at completion is stale (3D changed): left out of the mismatch, disagreement and undetermined counts.
		std::uint64_t ownerRef = 0, ownerRoot = 0;
		bool stale = false;
		// Capture facts
		std::uint64_t shaderFlags = 0;
		std::int8_t materialFeature = 0;
		float materialAlpha = 1.0f;
		bool alphaTest = false, alphaBlend = false, twoSided = false, physics = false;
		std::uint8_t alphaFunc = 0, alphaThreshold = 0;
		std::int8_t headPartType = -1, bipedSlot = -1;
		std::uint32_t itemFormID = 0, addonFormID = 0;
		std::int16_t itemFormType = -1;
		bool isSkinItem = false;
		// Data-driven class
		DataClass dataClass = DataClass::Undetermined;
		Rule dataRule = Rule::None;
		Confidence confidence = Confidence::Undetermined;
		std::uint8_t alphaMode = 0;  // 0 opaque, 1 binary (every traced cut-out today); 2 multiplicative is set by R3 / R4 only
		// Legacy column (every consumer reads only this in S1.1)
		std::uint8_t legacyHairKind = 0;   // HairKind: 0 / 1 tint / 2 name or texture word
		std::uint8_t legacyPartClass = 0;  // PartClassOf (RayProbe::PartClass)
		bool legacyPhysics = false, legacyTinyFace = false, legacyOverlay = false, legacyHelper = false;
		bool legacyVegetation = false, legacyWindowMask = false, legacyEdgeOnlyOpaque = false, legacyBlendTraced = false;
		std::uint8_t legacyCategory = 0;   // RayTracingRT::InstanceCategory
		// Substitutions (replay of old snapshots): which legacy fields were taken from the recorded production decision
		std::uint8_t substituted = 0;      // kSub* bits: hair kind, part class, physics, vegetation, window mask, tiny face
		// Twins (capture-time hair pairs, spec section 4): recorded, not consumed
		std::uint32_t twinOf = UINT32_MAX;
		TwinRole twinRole = TwinRole::None;
		// Reserved (zeroed, documented in spec section 2.1)
		bool viewmodel = false, worldBody = false, inRtOnly = false;
		std::uint32_t fixtureOf = 0;
		std::uint8_t tBiasClass = 0, blasGeometryFlags = 0;
		float texelDensity = 0.0f;
	};

	/// (S1.1 review SF1) Release counters of the record work (Diagnostics > Shape Records): what the capture loops spend per frame on records, and
	/// what the on-demand completion (class facts + data class, outside the capture loops) spent.
	struct RecordClock
	{
		double frameMs = 0.0, maxFrameMs = 0.0, totalMs = 0.0;  // capture-time record work: this frame, the largest frame, the session
		double completeMs = 0.0, maxCompleteMs = 0.0;          // on-demand completion: the session, the largest call
		void Frame() { frameMs = 0.0; }
		void Add(double a_ms)
		{
			frameMs += a_ms;
			totalMs += a_ms;
			maxFrameMs = maxFrameMs > frameMs ? maxFrameMs : frameMs;
		}
		void AddComplete(double a_ms)
		{
			completeMs += a_ms;
			maxCompleteMs = maxCompleteMs > a_ms ? maxCompleteMs : a_ms;
		}
	};

	inline constexpr std::uint8_t kSubHairKind = 1, kSubPartClass = 2, kSubPhysics = 4, kSubVegetation = 8, kSubWindowMask = 16, kSubTinyFace = 32;


	// ---- (A2, plan-unification "起点、法线、分类各一份") The ONE receiver classification of a character shape's material. Decided once per shape from
	// its material feature (the engine picks the Lighting technique from the same feature: FACEGEN / FACEGEN_RGB_TINT = Lighting's SKIN, HairTint =
	// Lighting's HAIR); every reader takes it from here: Ray Tracing's part classes (LegacyPartClass, LegacyHairKind), Advanced Skin
	// (Skin::BSLightingShader_SetupMaterial), and through Lighting's G-buffer skin mark the RT receiver marks (PrepareCS) -- which Lighting now
	// writes for every SKIN draw, with or without Subsurface Scattering (Lighting.hlsl, A2). ----
	/// The material is skin (a FaceGen head or a tinted body / hands).
	inline constexpr bool IsSkinMaterial(int a_materialFeature) { return a_materialFeature == kFeatureFaceGen || a_materialFeature == kFeatureFaceGenRGBTint; }
	/// The material is hair by its shader (HairTint), the one class Lighting shades as hair. RT's name / texture-path hair (LegacyHairKind 2) is
	/// an RT-only extension, kept for the traced shadows of wigs on other shaders (Lighting cannot change their technique).
	inline constexpr bool IsHairMaterial(int a_materialFeature) { return a_materialFeature == kFeatureHairTint; }
	// ---- Legacy rules, moved unchanged ----
	/// "hair" anywhere, case-insensitive (Characters.cpp ContainsHair).
	bool ContainsHair(const char* a_name);
	/// A plant word in a texture path, shape name or model path (Scene.cpp HasVegetationWord).
	bool HasVegetationWord(const char* a_text);
	/// HairKind: 1 hair-tint material, 2 "hair" in the name or (not an invisible helper) the diffuse path, else 0.
	int LegacyHairKind(const CharacterFacts& a_facts);
	/// TinyFacePart (47p / 49h): eyes, brows, mouth (and lashes with a_lashes) of radius (0, 8] under a FaceGen node.
	bool LegacyTinyFace(const CharacterFacts& a_facts, bool a_lashes);
	/// PartClassOf (53z).
	std::uint8_t LegacyPartClass(const CharacterFacts& a_facts, bool a_hair, bool a_physics);
	/// IsVegetation (45j): tree-anim flag, the owner's base form type (TREE / FLOR / GRAS) or model word, the shape name, the diffuse path.
	bool LegacyVegetation(const WorldFacts& a_facts);
	/// IsWindowMask's path rule (46c): the diffuse path under textures\masks\ (a Lighting shader with a readable diffuse path).
	bool LegacyWindowMaskPath(const WorldFacts& a_facts);

	// ---- Data-driven rules (spec section 3, s11-definitions S11.7) ----
	void ClassifyCharacter(const CharacterFacts& a_facts, ShapeRecord& io_record);
	/// a_cutout: traced as a cut-out (alpha test or the 47h blend cut-out).
	void ClassifyWorld(const WorldFacts& a_facts, bool a_cutout, ShapeRecord& io_record);

	/// Fills the capture-fact fields of a character record from its facts.
	void FillCharacterFacts(const CharacterFacts& a_facts, ShapeRecord& io_record);
	void FillWorldFacts(const WorldFacts& a_facts, ShapeRecord& io_record);

	// ---- (A2, contract 2026-12-19) The ONE hair-twin test: two of one actor's hair cut-outs are one physical layer drawn twice (KS Hairdos' Feather /
	// FeatherHl; multi-pass hair) when they have the same vertex, triangle and bone counts, the same bones (the caller says which: the bone node list
	// at capture, this frame's bone matrices in the Backend) and every sampled rest position within kTwinEpsilon. Never by name. Callers: the
	// capture record (FindHairTwins: Characters::AssignTwins), the R3 draw copies (Backend::UpdateDrawCopies), the replay-only R100 policy
	// (Backend::DetectHairTwins). Which copy is kept stays each consumer's (they answer different questions); the test is this one. ----
	inline constexpr float kTwinEpsilon = 1.0e-3f;
	enum class TwinTest : std::uint8_t
	{
		Twins = 0,
		DifferentShape,    // vertex / triangle / bone counts differ
		DifferentBones,    // the bones differ
		DifferentSamples,  // a sampled rest position differs by more than kTwinEpsilon (or the samples are not valid)
	};
	TwinTest HairTwinTest(std::uint32_t a_verticesA, std::uint32_t a_trianglesA, std::uint32_t a_bonesA, std::uint32_t a_verticesB, std::uint32_t a_trianglesB,
		std::uint32_t a_bonesB, bool a_sameBones, const float* a_samplesA, const float* a_samplesB, std::size_t a_floats, bool a_samplesValid);

	// ---- Capture-time hair twins (spec section 4; the DetectHairTwins rule moved to capture; recorded only) ----
	inline constexpr std::uint32_t kTwinSamples = 16;  // = RayTracingRT::kHairTwinSamples (the Backend's per-frame rule samples the same vertices)
	struct TwinFacts
	{
		std::uint32_t index = 0;          // caller's index (record)
		bool hairPart = false, cutout = false;
		std::uint32_t vertices = 0, triangles = 0, bones = 0;
		std::vector<std::uint64_t> boneNodes;  // bone node identities in order
		float samples[kTwinSamples * 3]{};     // rest positions at fixed vertex indices
		bool samplesValid = false;
		std::uint32_t threshold = 0;      // raster alpha threshold (0 - 255)
		std::uint64_t captureOrder = 0;   // later capture = larger
	};
	struct TwinPair
	{
		std::uint32_t keep = 0, drop = 0;  // TwinFacts::index
	};
	/// The pairs among one actor's shapes (DetectHairTwins' rule with the bone node list instead of this frame's matrices). Each shape is in at
	/// most one pair (first match in input order).
	std::vector<TwinPair> FindHairTwins(const std::vector<TwinFacts>& a_shapes);

	// ---- Names (reports, T7) ----
	const char* DataClassName(DataClass a_class);
	const char* RuleName(Rule a_rule);
	const char* ConfidenceName(Confidence a_confidence);
	const char* KindName(Kind a_kind);
	const char* PartClassName(std::uint8_t a_partClass);
	/// The legacy decision in the data class's terms (Per Shape list, report): hair / face detail (tiny face) / foliage / mask / part class.
	std::string LegacySummary(const ShapeRecord& a_record);
	/// S11.7 disagreement test: a non-empty list of what differs ("hair", "partClassHair", "foliage", "wsuMask", "faceDetail"), only for
	/// determined data classes.
	std::vector<const char*> Disagreements(const ShapeRecord& a_record);
}
