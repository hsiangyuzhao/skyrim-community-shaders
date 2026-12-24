#pragma once
// The one table of what the ray-traced scene holds: a shape's class from its material and geometry, and per class which rays it stops, where its
// geometry comes from and how its transparency is read. Engine-free: compiled into the plugin (Scene.cpp, Characters.cpp, SnapshotParts.cpp read
// the facts from the game) and into tools\scene_table_test (the facts of a capture's geometry\shapes.jsonl and characters\*.jsonl).

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <numeric>
#include <vector>

namespace RayTracingSceneTable
{
	/// BSShaderProperty::EShaderPropertyFlag bits the capture reads.
	namespace ShaderFlag
	{
		inline constexpr std::uint64_t kSkinned = 1ull << 1;
		inline constexpr std::uint64_t kCastShadows = 1ull << 9;
		inline constexpr std::uint64_t kRefraction = 1ull << 15;
		inline constexpr std::uint64_t kOwnEmit = 1ull << 22;
		inline constexpr std::uint64_t kDecal = 1ull << 26;
		inline constexpr std::uint64_t kDynamicDecal = 1ull << 27;
		inline constexpr std::uint64_t kExternalEmittance = 1ull << 29;
		inline constexpr std::uint64_t kLODLandscape = 1ull << 33;
		inline constexpr std::uint64_t kLODObjects = 1ull << 34;
		inline constexpr std::uint64_t kTwoSided = 1ull << 36;
		inline constexpr std::uint64_t kVertexColors = 1ull << 37;
		inline constexpr std::uint64_t kVertexLighting = 1ull << 42;
		inline constexpr std::uint64_t kTreeAnim = 1ull << 61;
		inline constexpr std::uint64_t kHDLODObjects = 1ull << 63;
	}

	/// BSGeometry::Type.
	namespace GeometryType
	{
		inline constexpr std::uint8_t kParticles = 1, kStripParticles = 2, kTriShape = 3, kDynamicTriShape = 4, kMeshLODTriShape = 5, kLODMultiIndexTriShape = 6,
									  kMultiIndexTriShape = 7, kSubIndexTriShape = 8, kSubIndexLandTriShape = 9, kMultiStreamInstanceTriShape = 10,
									  kParticleShaderDynamicTriShape = 11;
	}

	/// NiAlphaProperty::TestFunction.
	inline constexpr std::uint32_t kTestGreater = 4, kTestGreaterEqual = 6;

	/// Why a shape is not in the ray-traced scene. None: it is.
	enum class Why : std::uint8_t
	{
		None,
		// its class (the rows of kSceneTable)
		Morphing,
		DistantGeometry,
		Grass,
		Particles,
		OtherGeometry,
		OtherShader,
		Decal,
		Invisible,
		LodShader,
		NoCastFlag,
		Refraction,
		Billboard,
		Blended,
		FacePart,
		Overlay,
		// the user's switches
		PlantsOff,
		CutoutsOff,
		HairOff,
		PhysicsOff,
		CharacterCutoutsOff,
		CharactersOff,
		// not drawn
		Hidden,
		InactiveBranch,
		// its data
		CutoutUnread,
		NoCpuCopy,
		GeometryUnread,
		BadData,
		MissingBone,
		Placement,
		CutoutRecord,
		// limits
		Budget,
		// now
		HiddenInChunk,
		NotSeen,
		Building,
		HeldBack,
		KindOff,
		FarParts,
		StaleSkeleton,
		PoseUnread,
		FirstPersonOff,
		SkinningOff,
		ReflectionsOnly,
		Count
	};
	inline constexpr const char* kWhyText[] = { "", "a dynamic shape without a skin", "distant geometry (LOD shape)",
		"grass", "particles", "not a triangle shape",
		"not drawn with the Lighting shader", "decal", "material alpha 0 (invisible helper)", "LOD shader flag", "does not cast shadows",
		"refraction (heat haze)", "under a camera-facing billboard node", "alpha-blended", "tiny face part (eyes, brows, mouth)", "class: overlay (not traced)",
		"alpha-tested plant with Foliage on the shadow map", "alpha-tested with Cut-outs on the shadow map", "hair with Hair on the shadow map", "physics part (HDT) with physics parts off",
		"alpha-tested with alpha-tested casters off", "a character, and Characters is on the shadow map", "hidden node", "inactive child of a switch node", "alpha-tested, its texture or texture coordinates cannot be read", "no CPU copy of its vertices / indices",
		"geometry type not supported", "bad data (index / bone out of range, unknown vertex layout)", "a drawn vertex hangs on a bone that is not there", "placement (skinned vertices outside the game's bounds)",
		"alpha texture / record failed", "no room in the ray-traced scene's memory budget", "hidden since its cell was captured (still in the cell's chunk until the cell is captured anew)", "not met by the scene (its cell is not captured)",
		"its acceleration structure or texture is being built", "ready, waiting for the area's hand-off", "left to the shadow map by Objects in Ray Tracing",
		"a part of a far character that keeps its body only", "skeleton not where its character is", "its bones could not be read this frame", "the player in first person, set to the shadow map", "moved by bones, and the skinning is not running", "terrain: reflections alone meet it" };
	static_assert(std::size(kWhyText) == static_cast<std::size_t>(Why::Count));
	[[nodiscard]] constexpr const char* Text(Why a_why) { return kWhyText[static_cast<std::size_t>(a_why)]; }

	/// Where a class's triangles come from.
	enum class Source : std::uint8_t
	{
		None,
		World,  // a cell chunk, or an instance of its own
		Skin,   // the skinning path
		Land    // a cell's terrain quadrants
	};
	/// How a ray reads its transparency.
	enum class Surface : std::uint8_t
	{
		None,
		Solid,
		Cutout  // the diffuse texture's alpha against the threshold
	};

	enum class Class : std::uint8_t
	{
		Solid,
		SolidEdges,     // an alpha test that only trims edges (roof tiles, plank ends)
		Cutout,
		PlantCutout,
		WindowMask,     // Window Shadows Ultimate
		BlendCutout,    // no test, a full material, its shape in the texture's alpha
		Body,           // a character's solid part
		BodyCutout,
		Skin,           // a world object moved by bones (banner, chain, book)
		SkinCutout,
		Land,
		Morphing,
		DistantGeometry,
		Grass,
		Particles,
		OtherGeometry,
		OtherShader,
		Decal,
		Invisible,
		LodShader,
		NoCastFlag,
		Refraction,
		Billboard,
		Blended,
		FacePart,
		Overlay,
		UntracedCutout,
		Count
	};
	struct Row
	{
		Class cls;
		bool sun;         // stops the sun's rays
		bool lamps;       // ... the lamps' rays
		bool ambient;     // ... ambient occlusion's
		bool reflection;  // is hit by reflection and global-illumination rays
		Source source;
		Surface surface;
		Why why;          // a class of no ray: the reason (UntracedCutout: the answer says which)
	};
	inline constexpr Row kSceneTable[] = {
		{ Class::Solid, true, true, true, true, Source::World, Surface::Solid, Why::None },
		{ Class::SolidEdges, true, true, true, true, Source::World, Surface::Solid, Why::None },
		{ Class::Cutout, true, true, true, true, Source::World, Surface::Cutout, Why::None },
		{ Class::PlantCutout, true, true, true, true, Source::World, Surface::Cutout, Why::None },
		{ Class::WindowMask, true, true, true, true, Source::World, Surface::Cutout, Why::None },
		{ Class::BlendCutout, true, true, true, true, Source::World, Surface::Cutout, Why::None },
		{ Class::Body, true, true, true, true, Source::Skin, Surface::Solid, Why::None },
		{ Class::BodyCutout, true, true, true, true, Source::Skin, Surface::Cutout, Why::None },
		{ Class::Skin, true, true, true, true, Source::Skin, Surface::Solid, Why::None },
		{ Class::SkinCutout, true, true, true, true, Source::Skin, Surface::Cutout, Why::None },
		{ Class::Land, false, false, false, true, Source::Land, Surface::Solid, Why::None },
		{ Class::Morphing, false, false, false, false, Source::None, Surface::None, Why::Morphing },
		{ Class::DistantGeometry, false, false, false, false, Source::None, Surface::None, Why::DistantGeometry },
		{ Class::Grass, false, false, false, false, Source::None, Surface::None, Why::Grass },
		{ Class::Particles, false, false, false, false, Source::None, Surface::None, Why::Particles },
		{ Class::OtherGeometry, false, false, false, false, Source::None, Surface::None, Why::OtherGeometry },
		{ Class::OtherShader, false, false, false, false, Source::None, Surface::None, Why::OtherShader },
		{ Class::Decal, false, false, false, false, Source::None, Surface::None, Why::Decal },
		{ Class::Invisible, false, false, false, false, Source::None, Surface::None, Why::Invisible },
		{ Class::LodShader, false, false, false, false, Source::None, Surface::None, Why::LodShader },
		{ Class::NoCastFlag, false, false, false, false, Source::None, Surface::None, Why::NoCastFlag },
		{ Class::Refraction, false, false, false, false, Source::None, Surface::None, Why::Refraction },
		{ Class::Billboard, false, false, false, false, Source::None, Surface::None, Why::Billboard },
		{ Class::Blended, false, false, false, false, Source::None, Surface::None, Why::Blended },
		{ Class::FacePart, false, false, false, false, Source::None, Surface::None, Why::FacePart },
		{ Class::Overlay, false, false, false, false, Source::None, Surface::None, Why::Overlay },
		{ Class::UntracedCutout, false, false, false, false, Source::None, Surface::None, Why::CutoutsOff },
	};
	static_assert(std::size(kSceneTable) == static_cast<std::size_t>(Class::Count) && [] {
		for (std::size_t i = 0; i < std::size(kSceneTable); ++i)
			if (kSceneTable[i].cls != static_cast<Class>(i))
				return false;
		return true;
	}());
	[[nodiscard]] constexpr const Row& RowOf(Class a_class) { return kSceneTable[static_cast<std::size_t>(a_class)]; }

	/// The class a reason of the skinning path stands for (one that is none of the class: a body part, or a world object's skin).
	[[nodiscard]] constexpr Class ClassOf(Why a_why, bool a_world)
	{
		for (const auto& row : kSceneTable)
			if (row.why == a_why && a_why != Why::None && row.cls != Class::UntracedCutout)
				return row.cls;
		return a_world ? Class::Skin : Class::Body;
	}

	/// TLAS instance mask bits (the shaders' masks: RayLibConstants.hlsli and the trace shaders).
	namespace Mask
	{
		inline constexpr std::uint32_t kWorld = 0x01;
		inline constexpr std::uint32_t kPlayer = 0x02;
		inline constexpr std::uint32_t kNpc = 0x04;
		inline constexpr std::uint32_t kReflectionOnly = 0x08;  // terrain: the sun, lamp and ambient rays leave this bit out
	}
	/// The one conversion of a row into the instance mask.
	[[nodiscard]] constexpr std::uint32_t MaskOf(Class a_class, bool a_npc = false)
	{
		const Row& row = RowOf(a_class);
		if (!row.sun && !row.lamps && !row.ambient)
			return row.reflection ? Mask::kReflectionOnly : 0u;
		return a_class == Class::Body || a_class == Class::BodyCutout ? (a_npc ? Mask::kNpc : Mask::kPlayer) : Mask::kWorld;
	}

	/// What the class rules read of a shape at once. The dearer facts are asked for only by the rule that needs one (Classify's a_reads).
	struct Facts
	{
		std::uint8_t type = 0;        // BSGeometry::Type
		bool lighting = false;        // drawn with the Lighting shader
		std::uint64_t shaderFlags = 0;
		bool skinned = false;         // it has a skin instance
		bool alphaTest = false, alphaBlend = false;
		std::uint8_t alphaThreshold = 0;
		float radius = 0.0f;          // its world bound's (the edges rule alone reads it)
	};
	/// What decides for whole kinds of shapes where they go: the user's switches (Objects in Ray Tracing) and what has been switched off (no driver support, a
	/// fault). Not here: what is true of one character on one frame (first person, a skeleton not at its place, a far one's parts: Characters::Update), nor
	/// what the game does not draw now (NotDrawn).
	struct State
	{
		bool buildings = true, objects = true, trees = false;
		bool foliage = false;         // plants' cut-outs: ray traced (or both)
		bool foliageBoth = false;     // ... and kept in the sun cascades
		bool cutouts = false;         // Cut-outs
		bool windowMasks = false;     // window masks indoors
		bool edgesAsSolid = true;     // Treat Mostly-Opaque Alpha-Tested Shapes as Opaque
		bool characters = true;
		bool hair = false;
		bool physics = false;
		bool characterCutouts = false;
		bool dropFaceParts = false;
		bool skinning = true;         // the skinning can run
		bool operator==(const State&) const = default;
		/// The same for every character (the rest is the placed objects').
		[[nodiscard]] constexpr bool SameForCharacters(const State& a_other) const
		{
			return characters == a_other.characters && hair == a_other.hair && physics == a_other.physics && characterCutouts == a_other.characterCutouts &&
			       dropFaceParts == a_other.dropFaceParts && skinning == a_other.skinning;
		}
	};

	/// How a reference's shapes follow it (never whether they go in), by its base object's form type (RE::FormType; Scene.cpp checks the numbers).
	enum class Follow : std::uint8_t
	{
		Baked,    // in the cell's chunks, where they were at the capture
		Movable,  // own instances, moved per frame (doors, projectiles, hazards, whatever else has a 3D)
		Item,
		Plant,
		Actor     // the characters' path
	};
	/// A shape's owner as its switch sees it. movedStatic: a static with instances of its own.
	struct Kind
	{
		Follow follow = Follow::Movable;
		bool movedStatic = false;
		[[nodiscard]] constexpr bool Static() const { return follow == Follow::Baked || movedStatic; }
		[[nodiscard]] constexpr bool Character() const { return follow == Follow::Actor; }
	};

	/// Who draws a traced shape besides the rays (CasterFilter.h), and who does not meet it.
	namespace Also
	{
		inline constexpr std::uint8_t kCascades = 1;   // the sun cascades keep it (Foliage: both)
		inline constexpr std::uint8_t kForward = 2;    // the forward cascades may hold it (for glass, water, fog): never plants
		inline constexpr std::uint8_t kCharacter = 4;  // a character's shape
		inline constexpr std::uint8_t kNoLamps = 8;    // the lamps' rays leave it out: a cut-out while they read none (Roll::SetLampCutouts)
	}
	struct Answer
	{
		Class cls = Class::OtherGeometry;
		Why why = Why::None;
		bool plant = false;           // an alpha-tested shape of a plant (the Foliage switch)
		bool cutoutUnread = false;    // its switch is on, its cut-out cannot be read
		std::uint8_t also = 0;        // Also:: of a traced one (Judge)
		[[nodiscard]] constexpr bool Traced() const { return why == Why::None && RowOf(cls).source != Source::None; }
		[[nodiscard]] constexpr bool Cutout() const { return Traced() && RowOf(cls).surface == Surface::Cutout; }
	};

	inline constexpr float kEdgesMinRadius = 128.0f;
	inline constexpr std::uint8_t kEdgesMaxThreshold = 128;

	[[nodiscard]] constexpr Answer Left(Class a_class) { return Answer{ a_class, RowOf(a_class).why }; }
	[[nodiscard]] constexpr Class TypeClass(std::uint8_t a_type)
	{
		switch (a_type) {
		case GeometryType::kTriShape:
		case GeometryType::kMeshLODTriShape:     // these three hold their whole mesh in the triangle shape they derive from
		case GeometryType::kMultiIndexTriShape:  // (the second index list is the snow layer's, which no shadow map draws)
		case GeometryType::kSubIndexTriShape:
			return Class::Solid;
		case GeometryType::kDynamicTriShape:
			return Class::Morphing;
		case GeometryType::kLODMultiIndexTriShape:
		case GeometryType::kSubIndexLandTriShape:
			return Class::DistantGeometry;
		case GeometryType::kMultiStreamInstanceTriShape:
			return Class::Grass;
		case GeometryType::kParticles:
		case GeometryType::kStripParticles:
		case GeometryType::kParticleShaderDynamicTriShape:
			return Class::Particles;
		default:
			return Class::OtherGeometry;
		}
	}

	/**
	 * @brief What a shape is, by its material and geometry and the switches of its class (Judge adds those of its owner).
	 *
	 * a_reads, each asked at most once per call:
	 *   bool Invisible()   the material's alpha is 0 (a helper mesh)
	 *   bool Plant()       vegetation (RayTracingShapeClass::LegacyVegetation)
	 *   bool WindowMask()  a window mask (RayTracingShapeClass::LegacyWindowMaskPath)
	 *   bool Readable()    its diffuse texture and texture coordinates can be traced (SceneCore::AlphaSourceFrom)
	 *   bool Billboard()   under a camera-facing node
	 *   bool Hair(), Physics(), FacePart()   of a character's part (RayTracingShapeClass)
	 */
	template <class Reads>
	[[nodiscard]] Answer Classify(const Facts& f, bool a_character, const State& a_on, Reads&& a_reads)
	{
		namespace F = ShaderFlag;
		const bool skin = !a_character && f.skinned;
		if (TypeClass(f.type) != Class::Solid && !((skin || a_character) && f.type == GeometryType::kDynamicTriShape))
			return Left(TypeClass(f.type));
		if (!f.lighting)
			return Left(Class::OtherShader);
		if (!a_character && !f.skinned && (f.shaderFlags & F::kSkinned))
			return Answer{ Class::Skin, Why::MissingBone };  // drawn as moved by bones, and it has none
		if (f.shaderFlags & (F::kDecal | F::kDynamicDecal))
			return Left(Class::Decal);
		if (a_reads.Invisible())
			return Left(Class::Invisible);
		const bool blendOnly = !f.alphaTest && f.alphaBlend;
		bool plant = false, mask = false, wanted = false, readable = false;
		if (!a_character) {
			if (blendOnly && a_on.cutouts && !a_reads.Plant())
				readable = a_reads.Readable();
			if (f.alphaTest) {
				plant = a_reads.Plant();
				mask = !plant && a_on.windowMasks && a_reads.WindowMask();
				wanted = plant ? a_on.foliage : a_on.cutouts;
				readable = (wanted || mask) && a_reads.Readable();
			}
		}
		if (f.shaderFlags & (F::kLODObjects | F::kLODLandscape))
			return Left(Class::LodShader);
		if (!(f.shaderFlags & F::kCastShadows))
			return Left(Class::NoCastFlag);
		if (f.shaderFlags & F::kRefraction)
			return Left(Class::Refraction);
		if (a_character) {
			if (a_reads.Billboard())
				return Left(Class::Billboard);
			if (blendOnly)
				return Left(Class::Blended);
			const bool hair = a_reads.Hair();
			if (hair && !a_on.hair)
				return Answer{ Class::Body, Why::HairOff };
			if (!hair && a_reads.Physics() && !a_on.physics)
				return Answer{ Class::Body, Why::PhysicsOff };
			if (f.alphaTest && !a_on.characterCutouts)
				return Answer{ Class::BodyCutout, Why::CharacterCutoutsOff };
			if (a_on.dropFaceParts && !hair && a_reads.FacePart())
				return Left(Class::FacePart);
			return Answer{ f.alphaTest ? Class::BodyCutout : Class::Body };
		}
		if (a_reads.Billboard())
			return Left(Class::Billboard);
		if (blendOnly)
			return readable && !skin ? Answer{ Class::BlendCutout } : Left(Class::Blended);
		if (!f.alphaTest)
			return Answer{ skin ? Class::Skin : Class::Solid };
		if (readable && skin)
			return Answer{ Class::SkinCutout, Why::None, plant };
		if (readable)
			return Answer{ plant ? Class::PlantCutout : (mask ? Class::WindowMask : Class::Cutout), Why::None, plant };
		// An alpha test that is not traced as a cut-out: solid when it only trims the edges of a large one-sided shape.
		const bool edges = a_on.edgesAsSolid && !skin && f.alphaThreshold <= kEdgesMaxThreshold && !f.alphaBlend &&
		                   !(f.shaderFlags & (F::kTwoSided | F::kTreeAnim)) && !plant && std::isfinite(f.radius) && f.radius >= kEdgesMinRadius;
		if (edges)
			return Answer{ Class::SolidEdges, Why::None, plant, wanted };
		return Answer{ Class::UntracedCutout, wanted || mask ? Why::CutoutUnread : (plant ? Why::PlantsOff : Why::CutoutsOff), plant, wanted };
	}

	/// A character's alpha-tested layer that coincides with an opaque part of the same character (Characters::OverlayOf).
	[[nodiscard]] constexpr Answer OverlayAnswer() { return Left(Class::Overlay); }

	/// THE rule whether the game draws a shape now, whatever its class (SceneWalk.h finds the two facts, from above and from below). Not drawn: hidden (itself or a node above it), or under the child a switch node does not draw. The scene holds a shape of an
	/// undrawn child all the same (the game can show it at any time); None: drawn.
	[[nodiscard]] constexpr Why NotDrawn(bool a_hidden, bool a_inactive) { return a_hidden ? Why::Hidden : a_inactive ? Why::InactiveBranch : Why::None; }

	[[nodiscard]] constexpr Follow FollowOf(std::uint8_t a_baseType)
	{
		switch (a_baseType) {
		case 0x1C:  // Container
		case 0x22:  // Static
		case 0x28:  // Furniture
			return Follow::Baked;
		case 0x2B:  // NPC
			return Follow::Actor;
		case 0x26:  // Tree
		case 0x27:  // Flora
			return Follow::Plant;
		case 0x17:  // Scroll
		case 0x1A:  // Armor
		case 0x1B:  // Book
		case 0x1E:  // Ingredient
		case 0x20:  // Misc
		case 0x21:  // Apparatus
		case 0x29:  // Weapon
		case 0x2A:  // Ammo
		case 0x2D:  // KeyMaster
		case 0x2E:  // AlchemyItem
		case 0x30:  // Note
		case 0x34:  // SoulGem
			return Follow::Item;
		default:
			return Follow::Movable;
		}
	}

	/// Its triangles come through the skinning path (Characters).
	[[nodiscard]] constexpr bool OnSkinPath(const Answer& a_answer) { return a_answer.Traced() && RowOf(a_answer.cls).source == Source::Skin; }

	/// Who draws a traced shape of this owner besides the rays. a_leaves: a plant's cut-out.
	[[nodiscard]] constexpr std::uint8_t AlsoOf(const Kind& a_owner, bool a_leaves, bool a_foliageBoth)
	{
		if (a_owner.Character())
			return Also::kCharacter;
		if (a_leaves)
			return a_foliageBoth ? Also::kCascades : std::uint8_t{ 0 };
		return a_owner.follow == Follow::Plant ? std::uint8_t{ 0 } : Also::kForward;
	}

	/// The reason that holds for every shape of an owner alike, whatever the shape (None: each is judged). a_skinned: moved by bones.
	[[nodiscard]] constexpr Why WholeOff(const Kind& a_owner, bool a_skinned, const State& a_on)
	{
		if (!a_on.skinning && (a_owner.Character() || a_skinned))
			return Why::SkinningOff;
		return a_owner.Character() && !a_on.characters ? Why::CharactersOff : Why::None;
	}

	/**
	 * @brief THE decision whether a shape goes into the ray-traced scene, as what, and who draws it besides: the scene, the characters and the snapshot ask
	 * this alone. A cut-out of a plant or of a static goes by its own switch (Foliage, Cut-outs), everything else by its owner's.
	 */
	template <class Reads>
	[[nodiscard]] Answer Judge(const Facts& f, const Kind& a_owner, const State& a_on, Reads&& a_reads)
	{
		if (const Why off = WholeOff(a_owner, f.skinned, a_on); off != Why::None)
			return Answer{ a_owner.Character() ? Class::Body : Class::Skin, off };
		Answer answer = Classify(f, a_owner.Character(), a_on, a_reads);
		if (!answer.Traced())
			return answer;
		const bool plant = a_owner.follow == Follow::Plant;
		if (!a_owner.Character() && !(answer.Cutout() && (plant || a_owner.Static())) && !(a_owner.Static() ? a_on.buildings : plant ? a_on.trees : a_on.objects))
			answer.why = Why::KindOff;
		else
			answer.also = AlsoOf(a_owner, answer.Cutout() && answer.plant, a_on.foliageBoth);
		return answer;
	}

	// ---- Which characters: every loaded one in the traced area, as far as the room for them goes ----

	/// The traced area ({ min x, min y, max x, max y }) holds this place. A loaded character is a candidate by this alone, at any distance.
	[[nodiscard]] constexpr bool InArea(const float (&a_rect)[4], float a_x, float a_y) { return a_x >= a_rect[0] && a_y >= a_rect[1] && a_x <= a_rect[2] && a_y <= a_rect[3]; }

	/// What a part takes of what is shared out by rank: skinning memory (its surface records and its share of the merged BLAS included), surface records,
	/// cut-out triangles (Backend.h SkinShapeRoom).
	struct Room
	{
		std::uint64_t bytes = 0, records = 0, cutouts = 0;
		constexpr Room& operator+=(const Room& a_other)
		{
			bytes += a_other.bytes;
			records += a_other.records;
			cutouts += a_other.cutouts;
			return *this;
		}
		[[nodiscard]] friend constexpr Room operator+(Room a_one, const Room& a_other) { return a_one += a_other; }
		[[nodiscard]] constexpr bool In(const Room& a_limit) const { return bytes <= a_limit.bytes && records <= a_limit.records && cutouts <= a_limit.cutouts; }
	};
	/// Kept free of the whole: what one frame may take in while those who leave are still there (they go at its end). As much as the largest person measured
	/// has in all (29.0 MB, 203,687 triangles in 27 captures), so a whole new 3D fits beside the old one.
	inline constexpr Room kReserve{ 32ull << 20, 262144, 262144 };
	/// A character (or a world object with bones) as this frame ranks it.
	struct Place
	{
		float distance = 0.0f;   // from the camera
		bool player = false;
		bool reachable = true;   // a ray of the frame may meet it (Relevance.h, a superset)
		bool in = false;         // it was in until now
		Room need;               // what all its parts take
	};
	/// One that is in counts as this much nearer than it is: two side by side do not take turns, and nobody much nearer waits for one farther away.
	inline constexpr float kStays = 0.85f;
	/// a is taken before b: the player, then what rays may meet, then the nearer one.
	[[nodiscard]] constexpr bool Before(const Place& a, const Place& b)
	{
		const float at = a.in ? a.distance * kStays : a.distance, bt = b.in ? b.distance * kStays : b.distance;
		return a.player != b.player ? a.player : a.reachable != b.reachable ? a.reachable : at < bt;
	}
	/**
	 * @brief THE decision who is in this frame: the first in order whose needs fit a_whole less kReserve together; the player always. One that does not fit
	 * keeps everyone behind it out, so whoever is in is before whoever is not. Whoever is in is captured: nothing asks for room again.
	 * a_order: the places in order (their rank); a_in: per place.
	 */
	template <class Places>
	void Admit(const Places& a_places, const Room& a_whole, std::vector<std::uint32_t>& o_order, std::vector<std::uint8_t>& o_in)
	{
		o_order.resize(a_places.size());
		std::iota(o_order.begin(), o_order.end(), 0u);
		std::stable_sort(o_order.begin(), o_order.end(), [&](std::uint32_t a, std::uint32_t b) { return Before(a_places[a], a_places[b]); });
		o_in.assign(a_places.size(), 0);
		Room used = kReserve;
		bool full = false;
		for (const std::uint32_t at : o_order) {
			const Place& place = a_places[at];
			// One that comes in needs a little more than it takes: it does not leave again at the next small change.
			const Room spare = place.in ? Room{} : Room{ place.need.bytes / 16, place.need.records / 16, place.need.cutouts / 16 };
			full = full || !(used + place.need + spare).In(a_whole);
			if (full && !place.player)
				continue;
			o_in[at] = 1;
			used += place.need;
		}
	}
	/// What the captures since the end of the last frame took in: at most kReserve (the first one always goes); the rest waits for the next frame.
	class Intake
	{
	public:
		[[nodiscard]] constexpr bool Takes(const Room& a_part) const { return taken_.bytes == 0 || (taken_ + a_part).In(kReserve); }
		constexpr void Took(const Room& a_part) { taken_ += a_part; }
		constexpr void FrameEnds() { taken_ = {}; }

	private:
		Room taken_;
	};
	/// What a part not measured yet takes, by its vertices. a_bytesPerVertex: of the measured ones.
	[[nodiscard]] constexpr Room Estimate(std::uint32_t a_vertices, double a_bytesPerVertex)
	{
		return { static_cast<std::uint64_t>(a_vertices * a_bytesPerVertex), a_vertices * 3ull / 2u, 0 };
	}

	/// Other Characters: All Parts Within: a farther one keeps its body alone, its hair, physics parts and cut-outs are Why::FarParts.
	inline constexpr float kFarPartsHysteresis = 105.0f;
	[[nodiscard]] constexpr bool BodyOnly(bool a_now, float a_distance, float a_limit)
	{
		return a_now ? !(a_distance < a_limit - kFarPartsHysteresis) : a_distance > a_limit + kFarPartsHysteresis;
	}

	// ---- Is it in the ray-traced scene now ----

	/// The table's answer for one shape in one frame. Why::None: its triangles are in every ray trace of that frame.
	struct Standing
	{
		Class cls = Class::OtherGeometry;
		Why why = Why::NotSeen;
		std::uint8_t also = 0;
		[[nodiscard]] constexpr bool Traced() const { return why == Why::None; }
		/// ... by the lamps' rays too.
		[[nodiscard]] constexpr bool Lamps() const { return Traced() && !(also & Also::kNoLamps); }
		bool operator==(const Standing&) const = default;
	};

	/// What a standing says to somebody who sees the game draw the shape. a_changing: it is being taken, or it changed a moment ago.
	enum class Verdict : std::uint8_t
	{
		Answered,   // traced, or left out for a reason
		Pending,
		Unanswered  // not traced, and nothing says why
	};
	[[nodiscard]] constexpr Verdict VerdictOf(const Standing& a_standing, bool a_changing)
	{
		switch (a_standing.why) {
		case Why::NotSeen:
		case Why::Hidden:  // the game draws it: these three are not true of it
		case Why::HiddenInChunk:
		case Why::InactiveBranch:
		case Why::Building:
		case Why::HeldBack:
			return a_changing ? Verdict::Pending : Verdict::Unanswered;
		default:
			return Verdict::Answered;
		}
	}
	/// THE check of the whole path by its result: of the shapes the game draws, those without an answer. a_shapes: ids; a_find(id): Standing;
	/// a_changing(id): bool. The missed-caster check, the snapshot and the tests ask this.
	template <class Shapes, class Find, class Changing>
	[[nodiscard]] std::vector<const void*> Unanswered(const Shapes& a_shapes, Find&& a_find, Changing&& a_changing)
	{
		std::vector<const void*> out;
		for (const void* shape : a_shapes)
			if (VerdictOf(a_find(shape), a_changing(shape)) == Verdict::Unanswered)
				out.push_back(shape);
		return out;
	}

	/**
	 * @brief Every shape the scene and the characters met, each with one standing: traced, or the reason it is not.
	 *
	 * A shape may be held more than once (a cell and its re-capture): it is traced while any holder traces it. Holders keep a reference to the shape, so
	 * an address here is never another shape's. Render thread, except Current() and what it returns.
	 */
	class Roll
	{
	public:
		using Id = const void*;
		/// One holder more, not tracing it.
		void Hold(Id a_shape, Class a_class, Why a_why);
		/// One holder less (one that does not trace it). a_left: the reason that stands for the holders left (None: it stays).
		void Drop(Id a_shape, Why a_left = Why::None);
		/// A holder that did not trace it does now: it is built, and stays in every traced frame until Untrace.
		void Trace(Id a_shape, std::uint8_t a_also);
		/// A holder that traced it does not any more.
		void Untrace(Id a_shape, Why a_why);
		/// The reason of a holder that does not trace it changed.
		void Set(Id a_shape, Why a_why);
		[[nodiscard]] Standing Find(Id a_shape) const;
		/// How many holders trace it now.
		[[nodiscard]] std::uint32_t Tracing(Id a_shape) const;
		[[nodiscard]] std::size_t Size() const { return entries_.size(); }
		[[nodiscard]] std::uint32_t TracedCount() const { return traced_; }
		/// Calls a_visit(Id, Standing) for every shape.
		template <class Visit>
		void ForEach(Visit&& a_visit) const
		{
			for (const auto& [shape, entry] : entries_)
				a_visit(shape, NowOf(entry));
		}

		/// One frame's standings, unchanging: any thread may keep and read it.
		class View
		{
		public:
			/// A shape no walk met: Why::NotSeen.
			[[nodiscard]] Standing Find(Id a_shape) const
			{
				const auto it = standings_->find(a_shape);
				return it != standings_->end() ? it->second : Standing{};
			}
			[[nodiscard]] std::uint32_t Frame() const { return frame_; }
			template <class Visit>
			void ForEach(Visit&& a_visit) const
			{
				for (const auto& [shape, standing] : *standings_)
					a_visit(shape, standing);
			}

		private:
			friend class Roll;
			using Map = ankerl::unordered_dense::map<Id, Standing>;
			std::shared_ptr<const Map> standings_ = std::make_shared<const Map>();
			std::uint32_t frame_ = 0;
		};
		/// Whether the lamps' rays of the coming frames stop at cut-outs (outdoors the point lights' quality decides, and the driver).
		void SetLampCutouts(bool a_on);
		/// Before the game draws the frame's shadow maps.
		void Publish(std::uint32_t a_frame);
		/// Any thread: the frame published last (never null).
		[[nodiscard]] std::shared_ptr<const View> Current() const { return current_.load(std::memory_order_acquire); }
		/// Calls that did not fit the entry (0 expected).
		[[nodiscard]] std::uint32_t Faults() const { return faults_; }

	private:
		struct Entry
		{
			std::uint16_t holders = 0, tracing = 0;
			Class cls = Class::OtherGeometry;
			Why why = Why::NotSeen;
			std::uint8_t also = 0;
		};
		[[nodiscard]] Standing NowOf(const Entry& a_entry) const
		{
			if (a_entry.tracing == 0)
				return { a_entry.cls, a_entry.why, 0 };
			const bool lamps = lampCutouts_ || RowOf(a_entry.cls).surface != Surface::Cutout;
			return { a_entry.cls, Why::None, static_cast<std::uint8_t>(a_entry.also | (lamps ? 0 : Also::kNoLamps)) };
		}
		ankerl::unordered_dense::map<Id, Entry> entries_;
		std::uint32_t traced_ = 0, faults_ = 0;
		bool changed_ = true, lampCutouts_ = true;
		std::atomic<std::shared_ptr<const View>> current_{ std::make_shared<const View>() };
	};
	/// The plugin's one roll.
	[[nodiscard]] Roll& TheRoll();

	/// Each frame, the entry of a shape its holder has captured: traced while the holder has it ready (a_waits: None) and the game draws it (a_away: None),
	/// else the reason. io_traced: whether this holder traces it.
	inline void Keep(Roll& a_roll, Roll::Id a_shape, std::uint8_t a_also, Why a_away, Why a_waits, bool& io_traced)
	{
		const Why why = a_away != Why::None ? a_away : a_waits;
		if (why == Why::None) {
			if (!io_traced)
				a_roll.Trace(a_shape, a_also);
		} else if (io_traced)
			a_roll.Untrace(a_shape, why);
		else
			a_roll.Set(a_shape, why);
		io_traced = why == Why::None;
	}
}
