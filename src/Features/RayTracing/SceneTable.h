#pragma once
// The one table of what the ray-traced scene holds: a shape's class from its material and geometry, and per class which rays it stops, where its
// geometry comes from and how its transparency is read. Engine-free: compiled into the plugin (Scene.cpp, Characters.cpp, SnapshotParts.cpp read
// the facts from the game) and into tools\scene_table_test (the facts of a capture's geometry\shapes.jsonl and characters\*.jsonl).

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>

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
									  kMultiIndexTriShape = 7, kSubIndexTriShape = 8;
	}

	/// NiAlphaProperty::TestFunction.
	inline constexpr std::uint32_t kTestGreater = 4, kTestGreaterEqual = 6;

	/// Why a shape is not in the ray-traced scene. None: it is.
	enum class Why : std::uint8_t
	{
		None,
		// its class (the rows of kSceneTable)
		Morphing,
		MeshLod,
		MultiIndex,
		SubIndex,
		Particles,
		OtherGeometry,
		OtherShader,
		Skinned,
		Decal,
		Invisible,
		TreeAnimated,
		LodShader,
		NoCastFlag,
		Refraction,
		Billboard,
		Blended,
		FacePart,
		Overlay,
		// a cut-out that is not traced as one, nor as a solid
		CutoutPlant,
		CutoutEdgesOff,
		CutoutOff,
		CutoutTwoSided,
		CutoutSmall,
		CutoutTest,
		// the user's switches
		HairOff,
		PhysicsOff,
		CharacterCutoutsOff,
		// not drawn
		Hidden,
		InactiveBranch,
		// its data
		NoCpuCopy,
		GeometryUnread,
		BadData,
		Placement,
		CutoutRecord,
		// limits
		Budget,
		ShapeCap,
		Count
	};
	inline constexpr const char* kWhyText[] = { "", "not a plain BSTriShape (BSDynamicTriShape)", "not a plain BSTriShape (BSMeshLODTriShape)",
		"not a plain BSTriShape (multi-index, snow)", "not a plain BSTriShape (sub-index)", "not a plain BSTriShape (particles)", "not a plain BSTriShape",
		"not drawn with the Lighting shader", "skinned", "decal", "material alpha 0 (invisible helper)", "tree-animated", "LOD shader flag", "does not cast shadows",
		"refraction (heat haze)", "under a camera-facing billboard node", "alpha-blended", "tiny face part (eyes, brows, mouth)", "class: overlay (not traced)",
		"alpha-tested (vegetation: leaves, bushes; follows the Foliage setting)",
		"alpha-tested (edge-only cutout; Treat Mostly-Opaque Alpha-Tested Shapes as Opaque is off)", "alpha-tested", "alpha-tested (two-sided)", "alpha-tested (small)",
		"alpha-tested (threshold / test function)", "hair with Hair on the shadow map", "physics part (HDT) with physics parts off",
		"alpha-tested with alpha-tested casters off", "hidden node", "inactive child of a switch node", "no CPU copy of its vertices / indices",
		"geometry type not supported", "bad data (index / bone out of range, unknown vertex layout)", "placement (skinned vertices outside the game's bounds)",
		"alpha texture / record failed", "refused by the backend (VRAM budget, size)", "past the shape cap per actor" };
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
		Land,
		Morphing,
		MeshLod,
		MultiIndex,
		SubIndex,
		Particles,
		OtherGeometry,
		OtherShader,
		Skinned,
		Decal,
		Invisible,
		TreeAnimated,   // sways, outside trees and plants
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
		{ Class::Land, false, false, false, true, Source::Land, Surface::Solid, Why::None },
		{ Class::Morphing, false, false, false, false, Source::None, Surface::None, Why::Morphing },
		{ Class::MeshLod, false, false, false, false, Source::None, Surface::None, Why::MeshLod },
		{ Class::MultiIndex, false, false, false, false, Source::None, Surface::None, Why::MultiIndex },
		{ Class::SubIndex, false, false, false, false, Source::None, Surface::None, Why::SubIndex },
		{ Class::Particles, false, false, false, false, Source::None, Surface::None, Why::Particles },
		{ Class::OtherGeometry, false, false, false, false, Source::None, Surface::None, Why::OtherGeometry },
		{ Class::OtherShader, false, false, false, false, Source::None, Surface::None, Why::OtherShader },
		{ Class::Skinned, false, false, false, false, Source::None, Surface::None, Why::Skinned },
		{ Class::Decal, false, false, false, false, Source::None, Surface::None, Why::Decal },
		{ Class::Invisible, false, false, false, false, Source::None, Surface::None, Why::Invisible },
		{ Class::TreeAnimated, false, false, false, false, Source::None, Surface::None, Why::TreeAnimated },
		{ Class::LodShader, false, false, false, false, Source::None, Surface::None, Why::LodShader },
		{ Class::NoCastFlag, false, false, false, false, Source::None, Surface::None, Why::NoCastFlag },
		{ Class::Refraction, false, false, false, false, Source::None, Surface::None, Why::Refraction },
		{ Class::Billboard, false, false, false, false, Source::None, Surface::None, Why::Billboard },
		{ Class::Blended, false, false, false, false, Source::None, Surface::None, Why::Blended },
		{ Class::FacePart, false, false, false, false, Source::None, Surface::None, Why::FacePart },
		{ Class::Overlay, false, false, false, false, Source::None, Surface::None, Why::Overlay },
		{ Class::UntracedCutout, false, false, false, false, Source::None, Surface::None, Why::CutoutOff },
	};
	static_assert(std::size(kSceneTable) == static_cast<std::size_t>(Class::Count) && [] {
		for (std::size_t i = 0; i < std::size(kSceneTable); ++i)
			if (kSceneTable[i].cls != static_cast<Class>(i))
				return false;
		return true;
	}());
	[[nodiscard]] constexpr const Row& RowOf(Class a_class) { return kSceneTable[static_cast<std::size_t>(a_class)]; }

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
		return row.source == Source::Skin ? (a_npc ? Mask::kNpc : Mask::kPlayer) : Mask::kWorld;
	}

	/// What the class rules read of a shape at once. The dearer facts are asked for only by the rule that needs one (Classify's a_reads).
	struct Facts
	{
		bool character = false;       // under an actor's 3D
		std::uint8_t type = 0;        // BSGeometry::Type
		bool lighting = false;        // drawn with the Lighting shader
		std::uint64_t shaderFlags = 0;
		bool skinned = false;         // it has a skin instance
		bool alphaTest = false, alphaBlend = false;
		std::uint8_t alphaFunc = 0, alphaThreshold = 0;
		float radius = 0.0f;          // its world bound's
		bool inPlant = false;         // of a tree's or plant's reference
	};
	/// The user's switches (Ray Tracing > Advanced, Characters).
	struct Switches
	{
		bool foliage = false;         // Foliage: ray traced (or both)
		bool cutouts = false;         // Cut-outs
		bool windowMasks = false;     // window masks indoors
		bool edgesAsSolid = true;     // Treat Mostly-Opaque Alpha-Tested Shapes as Opaque
		bool hair = false;
		bool physics = false;
		bool characterCutouts = false;
		bool dropFaceParts = false;
	};
	struct Answer
	{
		Class cls = Class::OtherGeometry;
		Why why = Why::None;
		bool plant = false;           // an alpha-tested shape of a plant (the Foliage switch)
		bool cutoutUnread = false;    // its switch is on, its cut-out cannot be read
		[[nodiscard]] constexpr bool Traced() const { return why == Why::None && RowOf(cls).source != Source::None; }
		[[nodiscard]] constexpr bool Cutout() const { return Traced() && RowOf(cls).surface == Surface::Cutout; }
	};

	inline constexpr float kCutoutMinRadius = 24.0f;
	inline constexpr float kEdgesMinRadius = 128.0f;
	inline constexpr std::uint8_t kEdgesMaxThreshold = 128;

	[[nodiscard]] constexpr Answer Left(Class a_class) { return Answer{ a_class, RowOf(a_class).why }; }
	[[nodiscard]] constexpr Class TypeClass(std::uint8_t a_type)
	{
		switch (a_type) {
		case GeometryType::kTriShape:
			return Class::Solid;
		case GeometryType::kDynamicTriShape:
			return Class::Morphing;
		case GeometryType::kMeshLODTriShape:
			return Class::MeshLod;
		case GeometryType::kMultiIndexTriShape:
		case GeometryType::kLODMultiIndexTriShape:
			return Class::MultiIndex;
		case GeometryType::kSubIndexTriShape:
			return Class::SubIndex;
		case GeometryType::kParticles:
		case GeometryType::kStripParticles:
			return Class::Particles;
		default:
			return Class::OtherGeometry;
		}
	}

	/**
	 * @brief The one decision whether a shape goes into the ray-traced scene, and as what.
	 *
	 * a_reads, each asked at most once per call:
	 *   bool Invisible()   the material's alpha is 0 (a helper mesh)
	 *   bool Plant()       vegetation (RayTracingShapeClass::LegacyVegetation)
	 *   bool WindowMask()  a window mask (RayTracingShapeClass::LegacyWindowMaskPath)
	 *   bool Readable()    its diffuse texture, texcoords and alpha test can be traced (SceneCore::AlphaSourceFrom)
	 *   bool Billboard()   under a camera-facing node
	 *   bool Hair(), Physics(), FacePart()   of a character's part (RayTracingShapeClass)
	 */
	template <class Reads>
	[[nodiscard]] Answer Classify(const Facts& f, const Switches& a_on, Reads&& a_reads)
	{
		namespace F = ShaderFlag;
		if (!f.character && TypeClass(f.type) != Class::Solid)
			return Left(TypeClass(f.type));
		if (!f.lighting)
			return Left(Class::OtherShader);
		if (!f.character && ((f.shaderFlags & F::kSkinned) || f.skinned))
			return Left(Class::Skinned);
		if (f.shaderFlags & (F::kDecal | F::kDynamicDecal))
			return Left(Class::Decal);
		if (a_reads.Invisible())
			return Left(Class::Invisible);
		const bool blendOnly = !f.alphaTest && f.alphaBlend;
		const bool large = std::isfinite(f.radius) && f.radius >= kCutoutMinRadius;
		bool plant = false, mask = false, wanted = false, readable = false;
		if (!f.character) {
			if (blendOnly && a_on.cutouts && !a_reads.Plant())
				readable = large && a_reads.Readable();
			if (f.alphaTest) {
				plant = a_reads.Plant();
				mask = !plant && a_on.windowMasks && a_reads.WindowMask();
				wanted = plant ? a_on.foliage : a_on.cutouts;
				readable = (wanted || mask) && large && a_reads.Readable();
			}
			if ((f.shaderFlags & F::kTreeAnim) && !f.inPlant && !readable)
				return Left(Class::TreeAnimated);
		}
		if (f.shaderFlags & (F::kLODObjects | F::kLODLandscape))
			return Left(Class::LodShader);
		if (!(f.shaderFlags & F::kCastShadows))
			return Left(Class::NoCastFlag);
		if (f.shaderFlags & F::kRefraction)
			return Left(Class::Refraction);
		if (f.character) {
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
			return readable ? Answer{ Class::BlendCutout } : Left(Class::Blended);
		if (!f.alphaTest)
			return Answer{ Class::Solid };
		if (readable)
			return Answer{ plant ? Class::PlantCutout : (mask ? Class::WindowMask : Class::Cutout), Why::None, plant };
		// An alpha test that is not traced as a cut-out: solid when it only trims the edges of a large one-sided shape.
		const bool edges = (f.alphaFunc == kTestGreater || f.alphaFunc == kTestGreaterEqual) && f.alphaThreshold <= kEdgesMaxThreshold && !f.alphaBlend &&
		                   !(f.shaderFlags & (F::kTwoSided | F::kTreeAnim)) && !plant && std::isfinite(f.radius) && f.radius >= kEdgesMinRadius;
		if (edges && a_on.edgesAsSolid)
			return Answer{ Class::SolidEdges, Why::None, plant, wanted };
		return Answer{ Class::UntracedCutout,
			plant                             ? Why::CutoutPlant :
			!a_on.edgesAsSolid                ? (edges ? Why::CutoutEdgesOff : Why::CutoutOff) :
			(f.shaderFlags & F::kTwoSided)    ? Why::CutoutTwoSided :
			!(f.radius >= kEdgesMinRadius)    ? Why::CutoutSmall :
			                                    Why::CutoutTest,
			plant, wanted };
	}

	/// A character's alpha-tested layer that coincides with an opaque part of the same character (Characters::OverlayOf).
	[[nodiscard]] constexpr Answer OverlayAnswer() { return Left(Class::Overlay); }

	/// What a walk over a 3D does at a node. a_ownInstances: the walk of a reference with instances of its own.
	[[nodiscard]] constexpr Why NodeWhy(bool a_hidden, bool a_billboard, bool a_inactive, bool a_ownInstances)
	{
		return a_hidden ? Why::Hidden : a_billboard ? Why::Billboard : a_inactive && !a_ownInstances ? Why::InactiveBranch : Why::None;
	}

	/// How a reference's shapes follow it, by its base object's form type (RE::FormType; Scene.cpp checks the numbers).
	enum class Follow : std::uint8_t
	{
		Baked,    // in the cell's chunks, where they were at the capture
		Movable,  // own instances, moved per frame
		Item,
		Plant,
		Actor,    // the characters' path
		None      // not taken
	};
	[[nodiscard]] constexpr Follow FollowOf(std::uint8_t a_baseType)
	{
		switch (a_baseType) {
		case 0x1C:  // Container
		case 0x22:  // Static
		case 0x28:  // Furniture
			return Follow::Baked;
		case 0x2B:  // NPC
			return Follow::Actor;
		case 0x18:  // Activator
		case 0x19:  // TalkingActivator
		case 0x1D:  // Door
		case 0x1F:  // Light
		case 0x24:  // MovableStatic
			return Follow::Movable;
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
			return Follow::None;
		}
	}
	/// A reference whose 3D carries the editor-marker flag is left out whole.
	inline constexpr bool kSkipEditorMarkers = true;

	/// The user's switches per kind of reference (Ray Tracing > Advanced > Objects in Ray Tracing).
	struct KindSwitches
	{
		bool buildings = true, objects = true, trees = false;
	};
	/// Its solid shapes are ray traced. a_movedStatic: a static with a Havok-driven part (own instances).
	[[nodiscard]] constexpr bool KindOn(Follow a_follow, bool a_movedStatic, const KindSwitches& a_on)
	{
		return a_follow == Follow::Baked || a_movedStatic ? a_on.buildings : a_follow == Follow::Plant ? a_on.trees : a_on.objects;
	}

	// ---- Which characters ----
	inline constexpr std::uint32_t kMaxActors = 16;
	inline constexpr float kEnterDistance = 2840.0f;  // 40 m
	inline constexpr float kLeaveDistance = 3200.0f;
	inline constexpr std::uint32_t kMaxShapesPerActor = 64;
	/// A tracked character ranks at this share of its distance: two at about the same distance do not swap places at the cap.
	inline constexpr float kRankHysteresis = 0.85f;
	/// An NPC turns body-only beyond the distance + this, back to all its parts within the distance - this.
	inline constexpr float kBodyOnlyHysteresis = 105.0f;
	/// In range of the camera (squared distance).
	[[nodiscard]] inline bool CharacterInRange(float a_d2, bool a_tracked)
	{
		const float limit = a_tracked ? kLeaveDistance : kEnterDistance;
		return std::isfinite(a_d2) && a_d2 <= limit * limit;
	}
	/// Its solid parts only.
	[[nodiscard]] constexpr bool BodyOnly(bool a_now, float a_distance, float a_limit)
	{
		return a_now ? !(a_distance < a_limit - kBodyOnlyHysteresis) : a_distance > a_limit + kBodyOnlyHysteresis;
	}
}
