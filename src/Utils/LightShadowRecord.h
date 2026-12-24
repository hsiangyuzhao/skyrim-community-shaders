#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <span>
#include <string>
#include <utility>
#include <vector>

/**
 * @brief What a light's shadow map holds, remembered: the part of LightShadowCache that knows no engine.
 *
 * Record is the tree of scene objects one light's scene walk went through, with everything that decides how an object looks in the light's map.
 * Every frame Verify() compares it with the scene. A shape is either still (its image is in the light's kept map) or live (drawn every
 * frame), each for itself. What changes becomes live in the frame it changes, and the area it covered in the kept map is reported to be drawn
 * again; what stayed the same for half a second is taken back. The scene walk itself stays the engine's: Enter() only answers whether it goes
 * on below an object, and is told what it finds. FinishDraws() compares what was drawn with what was recorded.
 *
 * LightCache is one light's state and its plan for the frame.
 *
 * `Scene` supplies the object type and how it is read (LightShadowScene.h: the engine's; tools/light_shadow_record_test.cpp: a model of it).
 */
namespace LightShadow
{
	struct Sphere
	{
		float x = 0.0f, y = 0.0f, z = 0.0f, r = 0.0f;
	};

	/// Texels, x1 / y1 exclusive.
	struct Rect
	{
		int x0 = 0, y0 = 0, x1 = 0, y1 = 0;

		[[nodiscard]] bool Empty() const { return x0 >= x1 || y0 >= y1; }
		[[nodiscard]] bool Overlaps(const Rect& a_other) const { return x0 < a_other.x1 && a_other.x0 < x1 && y0 < a_other.y1 && a_other.y0 < y1; }
		[[nodiscard]] std::int64_t Area() const { return Empty() ? 0 : static_cast<std::int64_t>(x1 - x0) * (y1 - y0); }
	};

	/// How one half (or all) of a light's map was drawn: the matrix, eye and viewport the draws used.
	struct View
	{
		enum class Kind : std::uint8_t
		{
			kPerspective,
			kParaboloid  ///< Utility.hlsl RENDER_SHADOWMAP_PB: the matrix is a rigid view transform, `side` is ParabolaParam.y
		};
		Kind kind = Kind::kPerspective;
		float side = 1.0f;
		float matrix[4][4]{};   ///< clip = matrix x (world - eye, 1)
		float eye[3]{};
		float viewport[4]{};    ///< x, y, width, height
	};

	/// The view of a map from what the engine drew it with: its row-vector view-projection, eye and viewport. a_side: 1 or -1 for the halves of
	/// a paraboloid, 0 for a perspective map. False: no footprint can be worked out from it (the viewport is right all the same).
	inline bool MakeView(const float (&a_viewProj)[4][4], const float (&a_eye)[3], const float (&a_viewport)[4], float a_side, View& o_view)
	{
		std::memset(&o_view, 0, sizeof(o_view));
		auto& v = o_view.matrix;
		for (int r = 0; r < 4; ++r)
			for (int c = 0; c < 4; ++c)
				v[r][c] = a_viewProj[c][r];
		std::copy_n(a_eye, 3, o_view.eye);
		std::copy_n(a_viewport, 4, o_view.viewport);
		o_view.kind = a_side == 0.0f ? View::Kind::kPerspective : View::Kind::kParaboloid;
		o_view.side = a_side == 0.0f ? 1.0f : a_side;
		if (a_side == 0.0f)
			return true;
		// The paraboloid's footprint assumes a rigid view (any uniform scale), and w = 1: the shader hands the matrix' w on, by which the map's
		// coordinates are divided.
		if (v[3][0] != 0.0f || v[3][1] != 0.0f || v[3][2] != 0.0f || !(std::abs(v[3][3] - 1.0f) < 1e-6f))
			return false;
		const auto dot = [&v](int a, int b) { return v[a][0] * v[b][0] + v[a][1] * v[b][1] + v[a][2] * v[b][2]; };
		const float scale = std::sqrt(dot(0, 0));
		if (!(scale > 1e-6f) || std::abs(std::sqrt(dot(1, 1)) / scale - 1.0f) > 1e-3f || std::abs(std::sqrt(dot(2, 2)) / scale - 1.0f) > 1e-3f ||
			std::abs(dot(0, 1)) + std::abs(dot(0, 2)) + std::abs(dot(1, 2)) > 3e-3f * scale * scale)
			return false;
		for (int r = 0; r < 3; ++r)
			for (int c = 0; c < 4; ++c)
				v[r][c] /= scale;
		return true;
	}

	/// Where anything inside a sphere can land in a map.
	struct Footprint
	{
		Rect rects[2];
		std::uint8_t count = 0;
		bool anywhere = false;  ///< it cannot be bounded
	};

	/// Texels a footprint is widened by: rounding, and the rasterizer's own pixel coverage.
	inline constexpr int kFootprintMargin = 2;

	inline bool AddFootprint(const View& a_view, const Sphere& a_sphere, Footprint& io_footprint)
	{
		const float p[3] = { a_sphere.x - a_view.eye[0], a_sphere.y - a_view.eye[1], a_sphere.z - a_view.eye[2] };
		const auto& m = a_view.matrix;
		float x0 = std::numeric_limits<float>::max(), y0 = x0, x1 = -x0, y1 = -x0;
		if (a_view.kind == View::Kind::kPerspective) {
			// The projection of the box around the sphere is the hull of its projected corners as long as every corner is in front of the light.
			for (int corner = 0; corner < 8; ++corner) {
				const float q[3] = { p[0] + (corner & 1 ? a_sphere.r : -a_sphere.r), p[1] + (corner & 2 ? a_sphere.r : -a_sphere.r), p[2] + (corner & 4 ? a_sphere.r : -a_sphere.r) };
				const float w = m[3][0] * q[0] + m[3][1] * q[1] + m[3][2] * q[2] + m[3][3];
				if (!(w > 1e-3f))
					return false;
				const float x = (m[0][0] * q[0] + m[0][1] * q[1] + m[0][2] * q[2] + m[0][3]) / w;
				const float y = (m[1][0] * q[0] + m[1][1] * q[1] + m[1][2] * q[2] + m[1][3]) / w;
				x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
			}
		} else {
			// xy = tan(angle from the axis / 2): the stereographic projection, which maps the cone around a sphere to a circle.
			const float v[3] = { m[0][0] * p[0] + m[0][1] * p[1] + m[0][2] * p[2] + m[0][3], m[1][0] * p[0] + m[1][1] * p[1] + m[1][2] * p[2] + m[1][3],
				(m[2][0] * p[0] + m[2][1] * p[1] + m[2][2] * p[2] + m[2][3]) * a_view.side };
			const float length = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
			if (!(length > a_sphere.r * 1.001f))
				return false;
			const float cone = std::asin(std::min(a_sphere.r / length, 1.0f));
			const float across = std::sqrt(v[0] * v[0] + v[1] * v[1]);
			const float angle = std::atan2(across, v[2]);
			if (!(angle + cone < 3.0f))  // close to the pole that is infinitely far out
				return false;
			const float inner = std::tan((angle - cone) * 0.5f), outer = std::tan((angle + cone) * 0.5f);
			const float middle = (inner + outer) * 0.5f, radius = (outer - inner) * 0.5f;
			// s.xy / s.z with s.z = v.z + side: the second side comes out mirrored.
			const float cx = across > 0.0f ? middle * v[0] / across * a_view.side : 0.0f, cy = across > 0.0f ? middle * v[1] / across * a_view.side : 0.0f;
			const float reach = across > 0.0f ? radius : std::max(std::abs(inner), std::abs(outer));
			x0 = cx - reach, x1 = cx + reach, y0 = cy - reach, y1 = cy + reach;
		}
		if (!(x0 <= x1) || !(y0 <= y1))
			return false;
		const auto texel = [](float a_value, float a_low, float a_high) { return static_cast<int>(std::clamp(a_value, a_low, a_high)); };
		const auto& vp = a_view.viewport;
		const float left = vp[0], top = vp[1], right = vp[0] + vp[2], bottom = vp[1] + vp[3];
		Rect rect{ texel(std::floor(left + (x0 * 0.5f + 0.5f) * vp[2]) - kFootprintMargin, left, right), texel(std::floor(top + (0.5f - y1 * 0.5f) * vp[3]) - kFootprintMargin, top, bottom),
			texel(std::ceil(left + (x1 * 0.5f + 0.5f) * vp[2]) + kFootprintMargin, left, right), texel(std::ceil(top + (0.5f - y0 * 0.5f) * vp[3]) + kFootprintMargin, top, bottom) };
		if (!rect.Empty())
			io_footprint.rects[io_footprint.count++] = rect;
		return true;
	}

	/// The views of a light's map (two for an omni light) and its size.
	struct Map
	{
		View views[2];
		std::uint32_t count = 0;
		int width = 0, height = 0;

		[[nodiscard]] Footprint Of(const Sphere& a_sphere) const
		{
			Footprint footprint;
			footprint.anywhere = count == 0;
			for (std::uint32_t i = 0; i < count && !footprint.anywhere; ++i)
				footprint.anywhere = !AddFootprint(views[i], a_sphere, footprint);
			return footprint;
		}
	};

	/// How long something has to stay the same before it is taken as still, however often it moved before.
	struct Settle
	{
		static constexpr std::uint32_t kFrames = 4;
		static constexpr double kSeconds = 0.5;

		double since = 0.0;
		std::uint32_t sinceFrame = 0;

		void Moved(double a_now, std::uint32_t a_frame)
		{
			since = a_now;
			sinceFrame = a_frame;
		}
		[[nodiscard]] bool Done(double a_now, std::uint32_t a_frame) const
		{
			return a_frame - sinceFrame >= kFrames && a_now - since >= kSeconds;
		}
	};

	/// Joins rectangles that overlap until none do.
	inline void Merge(std::vector<Rect>& io_rects)
	{
		for (std::size_t i = 0; i < io_rects.size(); ++i)
			for (std::size_t j = i + 1; j < io_rects.size();) {
				if (!io_rects[i].Overlaps(io_rects[j])) {
					++j;
					continue;
				}
				const Rect& other = io_rects[j];
				io_rects[i] = { std::min(io_rects[i].x0, other.x0), std::min(io_rects[i].y0, other.y0), std::max(io_rects[i].x1, other.x1), std::max(io_rects[i].y1, other.y1) };
				io_rects[j] = io_rects.back();
				io_rects.pop_back();
				j = i + 1;
			}
	}

	/// Scene::Unkept's answers: 0 may be still, 1 a node that hands over what is not among its children; from 3 on, the scene's own. 2 is
	/// Record's: a root below another root, to which the walk comes a second time whatever happens above it.
	inline constexpr std::uint8_t kMayBeStill = 0, kOwnWalk = 1, kNested = 2;
	inline constexpr std::size_t kUnkeptCodes = 32;

	/**
	 * @brief What a light's scene walk starts from, each object once, in the order the engine first comes to it. The one answer to that question.
	 *
	 * a_list: what the engine wrote down for the light and the frame (BSShadowLight +0x528, made by 1412BACA0 right before the walk in every cell
	 * that has rooms: the rooms the light sees, the nodes neighbouring rooms share, what belongs to no room). While it has entries the engine
	 * walks them and nothing else; else it walks the scene's root (a_sceneRoot). The first entry, or the scene's root, is not walked while it is
	 * hidden (140D516D7 and 1412D6CDF, by 140C57140); the other entries are, hidden or not (140D51718).
	 */
	template <class Object>
	struct Roots
	{
		std::vector<Object> each;
		Object asked{};           ///< the first entry
		bool asleep = false;      ///< it is hidden: the walk does not go to it, but where it comes again
		std::uint32_t again = 0;  ///< entries that had come before: a node shared by two rooms is listed for each, a new light's list is written twice
	};
	template <class Object, class Hidden>
	void RootsOf(std::span<const Object> a_list, Object a_sceneRoot, const Hidden& a_hidden, Roots<Object>& o_roots)
	{
		o_roots.each.clear();
		o_roots.again = 0;
		const std::span<const Object> list = a_list.empty() ? std::span<const Object>(&a_sceneRoot, 1) : a_list;
		o_roots.asked = list[0];
		o_roots.asleep = list[0] && a_hidden(list[0]);
		static thread_local std::vector<std::pair<Object, std::uint32_t>> sorted;
		sorted.clear();
		for (std::uint32_t i = o_roots.asleep; i < list.size(); ++i)
			if (list[i])
				sorted.push_back({ list[i], i });
		const auto before = [](const auto& a_left, const auto& a_right) {
			return a_left.first != a_right.first ? std::less<Object>{}(a_left.first, a_right.first) : a_left.second < a_right.second;
		};
		std::sort(sorted.begin(), sorted.end(), before);
		const auto again = std::unique(sorted.begin(), sorted.end(), [](const auto& a_left, const auto& a_right) { return a_left.first == a_right.first; });
		o_roots.again = static_cast<std::uint32_t>(sorted.end() - again);
		sorted.erase(again, sorted.end());
		std::sort(sorted.begin(), sorted.end(), [](const auto& a_left, const auto& a_right) { return a_left.second < a_right.second; });
		for (const auto& entry : sorted)
			o_roots.each.push_back(entry.first);
	}

	/**
	 * @brief What one light's scene walk goes through, and what of it is in the light's kept map.
	 *
	 * Only shapes are still or live, each by its own clock. A shape goes into the kept map when it has been the same for Settle::kSeconds and
	 * the walk hands it to the light. Nodes say where the walk has to go: to live shapes, to foreign nodes (walked every frame; what they hand
	 * over is drawn, and counted shape by shape), and to nodes that changed. Below a node that changed in a way that decides about its children,
	 * the engine's walk goes everywhere for kRevisits frames; a still shape it hands over there is left out of the draws, one it does not hand
	 * over any more leaves the kept map in this frame. A change of a node's bound alone, or of its list of children, says nothing about the
	 * shapes below it: the walk looks at that node, and they stay still.
	 *
	 * The first node is no object: its children are what the walk starts from (RootsOf). The engine comes to each of them in every frame; whether
	 * one of them is hidden is RootsOf's to know, and nothing here looks at it. One the engine comes to again in the same walk is passed by: a
	 * second image of the same objects would change nothing.
	 *
	 * Addresses in a record are numbers to compare. An object is looked into only from its parent's list of children having been compared in
	 * this frame until the end of the light's walk, in one call without anything between in which the engine takes objects out of the scene; and
	 * at the light's draws, only shapes that were handed to the engine in this frame.
	 */
	template <class Scene>
	class Record
	{
	public:
		using Object = typename Scene::Object;
		static constexpr std::uint32_t kNone = UINT32_MAX;

		enum class Kind : std::uint8_t
		{
			kDead,
			kOpen,     ///< node: its children are known
			kForeign,  ///< node whose walk is its own affair (Scene::Unkept): walked every frame, whatever comes of it is drawn
			kStill,    ///< shape: compared, not walked to
			kLive      ///< shape: walked to and drawn every frame
		};
		enum class Casts : std::uint8_t
		{
			kUnknown,  ///< not drawn into a kept map yet
			kYes,
			kNo  ///< the engine makes no shadow draw of it; it still has to be marked as lit
		};

		struct Node
		{
			Object object{};
			std::uint32_t parent = kNone;
			std::uint32_t kids = 0, kidCount = 0, kidRoom = 0;  ///< range in kidObjects_ / kidRefs_, and how far it may grow there
			std::uint32_t liveBelow = 0;                        ///< reasons to walk to it: live shapes and foreign nodes below, unknown nodes with itself
			std::uint32_t forwardFrame = 0, enteredFrame = 0, revisitFrame = 0, boundFrame = 0;
			std::uint32_t turnedFrame = 0;  ///< the walk went on below it and had turned back there, or the other way round
			std::uint32_t probeFrame = 0;   ///< the self-check has the walk come to it: it is to turn back as it did
			Kind kind = Kind::kDead;
			std::uint8_t always = 0;    ///< kForeign: why
			std::uint8_t revisits = 0;  ///< walks still to go everywhere below it
			std::uint8_t looks = 0;     ///< walks still to come to it, at least
			bool known = true;          ///< the walk has been at it since it changed
			bool open = false;          ///< the last walk that came to it went on to its children
			bool foreign = false;       ///< it handed over something that is not among its children
			bool gone = false;          ///< the walk of this frame turned back at it or above
			Sphere bound;
			typename Scene::NodeState state;
		};
		struct Shape
		{
			Object object{};
			std::uint32_t parent = kNone;
			std::uint32_t forwardFrame = 0;  ///< the walk goes to it and its draws are sent to a map of ours
			std::uint32_t probeFrame = 0;    ///< ... the self-check's
			std::uint32_t appendFrame = 0;   ///< the walk handed it over
			std::uint32_t passFrame = 0;     ///< ... and the engine got it
			std::uint32_t changedFrame = 0;  ///< it had changed since it was compared when the walk came to it
			Kind kind = Kind::kDead;
			Casts casts = Casts::kUnknown;
			std::uint8_t always = 0;  ///< never still, and why (Scene::Unkept)
			std::uint8_t tries = 0;   ///< attempts in a row that ended without a draw
			bool attempt = false;     ///< live and settled: this frame's draws go into the kept map
			bool triedHanded = false; ///< the last of the tries: whether it was handed over
			bool expected = false;    ///< a probe: it is to be handed over ...
			bool expectedDraw = false; ///< ... and drawn
			bool reached = false;     ///< still: the walk hands it to the light
			bool measured = false;    ///< Scene::Measure has nothing left to do
			bool drawn = false;       ///< a draw of it came in this frame
			bool whole = false;       ///< nothing of it was in the kept map before that
			bool strayed = false;     ///< something that changed during the walk explains what became of it: nothing follows from that
			std::uint32_t footprintOf = 0, footprintSpace = 0;
			Settle settle;
			Footprint footprint;
			typename Scene::ShapeState state;
		};

		struct Counts
		{
			std::uint32_t nodes = 0, still = 0;
			std::uint32_t casting = 0;                         ///< of the still ones: with an image in the kept map
			std::uint32_t moving = 0;                          ///< shapes drawn in the last walk that may become still
			std::uint32_t unmeasured = 0;                      ///< still shapes whose space is not known
			std::array<std::uint32_t, kUnkeptCodes> unkept{};  ///< shapes handed over in the last walk that never will, by reason
		};

		// ---- a frame -----------------------------------------------------------------------------------------------------------------

		void Clear()
		{
			nodes_.clear();
			shapes_.clear();
			kidObjects_.clear();
			kidRefs_.clear();
			watches_.clear();
			forwarded_.clear();
			table_.clear();
			dirty_.clear();
			pending_.clear();
			holes_.clear();
			freeShapes_.clear();
			kidWaste_ = 0;
			unkept_.fill(0);
			disagrees_ = false;
			nestedRoots_ = 0;
			at_ = kNone;
		}
		/// Nothing was come to.
		[[nodiscard]] bool Empty() const { return nodes_.size() + shapes_.size() < 2; }
		/// Roots below another root.
		[[nodiscard]] std::uint32_t NestedRoots() const { return nestedRoots_; }
		/// More than this is not kept.
		static constexpr std::size_t kMostEntries = 60000;
		[[nodiscard]] bool TooLarge() const { return nodes_.size() + shapes_.size() > kMostEntries || kidObjects_.size() > kMostEntries * 8; }
		/// The room for lists of children, whoever has it.
		[[nodiscard]] std::size_t KidSpace() const { return kidObjects_.size(); }
		/// Between the comparison and the walk: moves the lists of children together once more than half of their room is given up (a list that
		/// outgrows its room gets another one). a_repaints: the light has much to do in this frame anyway; else only if it takes next to no time.
		void Tidy(bool a_repaints)
		{
			const std::size_t kept = kidObjects_.size() - kidWaste_;
			if (kidWaste_ < kLeastWaste || kidWaste_ < kept || (!a_repaints && kept > kMostMoved))
				return;
			static std::vector<Object> objects;  // stays as large as it was needed: no new memory in the middle of a frame
			static std::vector<std::uint32_t> refs;
			objects.reserve(kidObjects_.capacity());
			refs.reserve(kidRefs_.capacity());
			objects.resize(kept);
			refs.resize(kept);
			std::uint32_t to = 0;
			for (auto& node : nodes_) {  // the places without a node keep their room for the next one
				std::copy_n(kidObjects_.begin() + node.kids, node.kidCount, objects.begin() + to);
				std::copy_n(kidRefs_.begin() + node.kids, node.kidCount, refs.begin() + to);
				node.kids = to;
				to += node.kidRoom;
			}
			kidObjects_.swap(objects);
			kidRefs_.swap(refs);
			kidWaste_ = 0;
		}

		/// Before the first walk of a new record, which starts from a_roots.
		void Begin(const Roots<Object>& a_roots, std::uint32_t a_frame, double a_now)
		{
			Clear();
			// As much as other lights needed: growing means moving everything there is.
			nodes_.reserve(mostNodes_);
			shapes_.reserve(mostShapes_);
			kidObjects_.reserve(mostKids_);
			kidRefs_.reserve(mostKids_);
			frame_ = a_frame;
			now_ = a_now;
			auto& roots = nodes_.emplace_back();
			roots.kind = Kind::kOpen;
			roots.open = true;
			asked_ = a_roots.asked, asleep_ = a_roots.asleep;
			ChangeKids(0, a_roots.each);
			FindNested(a_roots.each, true);
		}
		/// Compares the record with the scene. a_mark: Reconcile(). a_full: there is no kept map, the walk of this frame goes everywhere
		/// (BeginWalk). False: there is no record that can be compared. What left the kept map is in Dirty().
		bool Verify(const Roots<Object>& a_roots, std::uint32_t a_frame, double a_now, std::uint32_t a_mark, bool a_full)
		{
			frame_ = a_frame;
			now_ = a_now;
			mark_ = a_mark;
			full_ = a_full;
			disagrees_ = touched_ = false;
			overlooked_ = 0;
			dirty_.clear();
			dirty_.swap(pending_);
			forwarded_.clear();
			if (nodes_.empty() || nodes_[0].foreign)
				return false;
			// Parents come before their children, and a node's list of children is compared before any of them is looked at: whatever is read
			// here is held by its parent now (a root by the engine's list, or by the scene).
			asked_ = a_roots.asked, asleep_ = a_roots.asleep;
			CheckRoots(a_roots.each);
			for (std::uint32_t i = 1; i < nodes_.size(); ++i) {
				if (i + kAhead < nodes_.size())
					Scene::PrefetchNode(nodes_[i + kAhead].object);
				CheckNode(i);
			}
			for (std::uint32_t i = 0; i < watches_.size(); ++i)
				CheckWatch(i);
			for (std::uint32_t i = 0; i < shapes_.size(); ++i) {
				if (i + kAhead < shapes_.size())
					Scene::PrefetchShape(shapes_[i + kAhead].object, shapes_[i + kAhead].state);
				CheckShape(i);
			}
			return true;
		}
		/// The spaces of what the kept map still shows but the scene does not any more, and of what cannot be relied on.
		[[nodiscard]] const std::vector<Sphere>& Dirty() const { return dirty_; }

		/// The first frame with a kept map: whatever has not changed so far is tried in it. Only what comes of that says what the light reaches.
		void Start()
		{
			for (std::uint32_t i = 0; i < nodes_.size(); ++i)
				if (nodes_[i].kind == Kind::kOpen)
					nodes_[i].revisits = kRevisits;  // from the next frame on: in this one the walk goes to all the shapes there are
			touched_ = true;
			for (std::uint32_t i = 0; i < shapes_.size(); ++i)
				if (auto& shape = shapes_[i]; shape.kind == Kind::kStill) {
					const Settle settle = shape.settle;
					ToLive(shape);
					shape.settle = settle;
					shape.attempt = true;
					Forward(i);
				}
		}
		/// Still shapes that have to be drawn into the kept map in this frame: all, or those that touch a rectangle.
		void SelectAll()
		{
			for (std::uint32_t i = 0; i < shapes_.size(); ++i)
				if (InKeptMap(shapes_[i])) {
					Forward(i);
					shapes_[i].whole = true;
				}
		}
		void SelectOverlapping(std::span<const Rect> a_rects, const Map& a_map, std::uint32_t a_mapSerial)
		{
			for (std::uint32_t i = 0; i < shapes_.size(); ++i)
				if (InKeptMap(shapes_[i]) && Touches(i, a_rects, a_map, a_mapSerial))
					Forward(i);
		}
		/// Up to a_count still shapes, from io_cursor on, for the self-check: the walk goes to them too, and their draws go to the self-check's own
		/// map. Those the light does not reach are among them: they must not be handed over; and with the first ones, the nodes the walk turned
		/// back at: it must turn back again. False: the end was reached.
		bool SelectProbes(std::uint32_t& io_cursor, std::uint32_t a_count)
		{
			for (std::uint32_t i = 0; i < nodes_.size() && !io_cursor; ++i)
				if (auto& node = nodes_[i]; node.kind == Kind::kOpen && node.known && !node.open) {
					node.probeFrame = frame_;
					SetUnknown(i);
				}
			for (; io_cursor < shapes_.size() && a_count; ++io_cursor) {
				auto& shape = shapes_[io_cursor];
				if (shape.kind != Kind::kStill || (shape.reached && shape.casts == Casts::kUnknown))
					continue;
				shape.probeFrame = frame_;
				shape.expected = shape.reached;
				shape.expectedDraw = InKeptMap(shape);
				Forward(io_cursor);
				--a_count;
			}
			return io_cursor < shapes_.size();
		}

		/// The kept map changes in this frame after all: what was selected for the self-check is drawn into it, over the same image, where it is
		/// still there.
		void ReleaseProbes()
		{
			for (const std::uint32_t index : forwarded_)
				if (InKeptMap(shapes_[index]))
					shapes_[index].probeFrame = 0;
		}

		// ---- the walk ----------------------------------------------------------------------------------------------------------------

		/// a_full: the engine's walk goes everywhere and everything is drawn as ever. Else it goes where there is something to do; after it,
		/// once more for what Reconcile() found (that walk leaves out what the first one handed over).
		void BeginWalk(bool a_full)
		{
			full_ = a_full;
			second_ = false;
			ToRoots();
			revisit_ = nodes_[0].revisitFrame == frame_;
			disagrees_ = false;
			unkept_.fill(0);
			lost_.clear();
		}
		/// After the walk of a new record.
		void NoteSize()
		{
			mostNodes_ = std::clamp(nodes_.size(), mostNodes_, kMostReserved);
			mostShapes_ = std::clamp(shapes_.size(), mostShapes_, kMostReserved);
			mostKids_ = std::clamp(kidObjects_.size(), mostKids_, kMostReserved * 4);
		}
		void BeginSecondWalk()
		{
			second_ = true;
			ToRoots();
		}
		/// The engine is back from a walk.
		void EndWalk()
		{
			if (at_ != 0)
				return;
			// It came to none of the roots; unless there is one, and another thread has hidden it since.
			disagrees_ |= nodes_[0].enteredFrame != frame_ && !(nodes_[0].kidCount == 1 && FellAsleep(kidObjects_[nodes_[0].kids]));
			Close(0);
			at_ = kNone;
		}

		/// Around each object the walk comes to; it goes on below the object if `forward`.
		struct Step
		{
			bool forward = true;
			bool revisit = false;
			std::uint8_t free = 0;
			std::uint32_t at = kNone, cursor = 0, shape = kNone;  // the surroundings, put back by Leave
			std::uint32_t opened = kNone;                         // the node this step went into
		};
		Step Enter(Object a_object)
		{
			bool overlooked = false;
			if (at_ != kNone && !free_ && nodes_[at_].enteredFrame != frame_) {
				auto& parent = nodes_[at_];
				parent.enteredFrame = frame_;
				if (!parent.open) {  // the walk had turned back here: what is known of the children is from before that
					overlooked = parent.probeFrame == frame_ && PathSame(at_);
					revisit_ = true;
					parent.turnedFrame = frame_;
				}
			}
			Step step;
			step.revisit = revisit_, step.free = free_, step.at = at_, step.cursor = cursor_, step.shape = shape_;
			shape_ = kNone;
			if (free_ || at_ == kNone)
				return step;
			const std::uint32_t slot = FindSlot(a_object);
			step.cursor = cursor_;  // the next child is looked for from there on
			if (slot == kNone) {
				if (at_ == 0) {
					if (!asleep_ || a_object != asked_)  // else another thread has shown it since: drawn in this frame, a root in the next
						nodes_[0].foreign = disagrees_ = true;  // it is not the walk that was asked for: nothing can be kept
				} else {
					// Unless another thread has just attached it: then the next comparison finds it in the list.
					const std::span<const Object> now = Scene::Kids(nodes_[at_].object);
					nodes_[at_].foreign |= std::find(now.begin(), now.end(), a_object) == now.end();  // Verify makes it so
				}
				free_ = kOwnWalk;
				return step;
			}
			if (at_ == 0 && std::exchange(rootSeen_[slot - nodes_[0].kids], true)) {
				step.forward = false;  // listed again
				return step;
			}
			std::uint32_t ref = kidRefs_[slot];
			overlooked_ += overlooked && ref != kWatched;  // a child that was hidden when it was compared has been shown since: that explains it
			if (ref < kFirstRef) {
				if (const auto& node = nodes_[at_]; slot + kAheadNew < node.kids + node.kidCount)
					Scene::PrefetchNew(kidObjects_[slot + kAheadNew]);
				ref = kidRefs_[slot] = NewEntry(a_object, at_, at_ == 0 && rootNested_[slot - nodes_[0].kids]);
			}
			if (IsShape(ref)) {
				shape_ = Index(ref);
				const auto& shape = shapes_[shape_];
				step.forward = full_ || revisit_ || shape.kind == Kind::kLive || shape.forwardFrame == frame_;
				return step;
			}
			const std::uint32_t index = Index(ref);
			const auto& node = nodes_[index];
			if (node.kind == Kind::kForeign) {
				free_ = node.always;
				return step;
			}
			step.forward = full_ || revisit_ || node.liveBelow || node.forwardFrame == frame_;
			if (step.forward) {
				step.opened = index;
				at_ = index;
				cursor_ = 0;
				revisit_ |= node.revisitFrame == frame_ && !second_;  // the first walk has been everywhere there
			}
			return step;
		}
		void Leave(const Step& a_step)
		{
			if (a_step.opened != kNone)
				Close(a_step.opened);
			revisit_ = a_step.revisit, free_ = a_step.free, at_ = a_step.at, cursor_ = a_step.cursor, shape_ = a_step.shape;
		}
		/// The walk hands an object to the light. False: the engine must not get it. It is still, and does not have to be drawn.
		bool Append(Object a_object)
		{
			if (free_) {
				++unkept_[free_];
				return true;
			}
			if (shape_ == kNone || shapes_[shape_].object != a_object)
				return true;
			auto& shape = shapes_[shape_];
			shape.appendFrame = frame_;
			if (shape.kind == Kind::kStill && !full_) {
				// Changed after it was compared: by the walk itself (a switch node that brings its child up to date, 140C63B24) or by another thread.
				if (shape.reached && !scene.Same(shape.object, shape.state)) {
					if (InKeptMap(shape))
						(second_ ? pending_ : lost_).push_back(scene.Space(shape.state));  // what this frame clears is settled before the second walk
					ToLive(shape);
					shape.changedFrame = frame_;
				} else if (!shape.reached)
					ToLive(shape);  // it was out of the light's reach: drawn from now on, and settled like anything that changed
				else if (shape.forwardFrame != frame_)
					return false;
			}
			shape.passFrame = frame_;
			if (shape.always)
				++unkept_[shape.always];
			return true;
		}
		/// The walk did not start from the roots it was to start from.
		[[nodiscard]] bool Disagrees() const { return disagrees_; }

		/// Right after the first walk of a frame with a kept map: what the light does not get any more becomes live, and what was its place in the
		/// kept map is in Lost(). The other still shapes get the mark (Verify's a_mark) that the engine sets on what the walk hands over.
		void Reconcile()
		{
			for (auto& node : nodes_)
				node.gone = touched_ && node.kind != Kind::kDead && ((node.parent != kNone && nodes_[node.parent].gone) || (node.boundFrame == frame_ && node.enteredFrame != frame_));
			LookAtStrays();
			for (auto& shape : shapes_) {
				if (shape.kind != Kind::kStill || !shape.reached)
					continue;
				const auto& parent = nodes_[shape.parent];
				if (shape.appendFrame == frame_ || (parent.revisitFrame != frame_ && !parent.gone)) {
					Scene::Mark(shape.object, mark_);
					continue;
				}
				if (InKeptMap(shape))
					lost_.push_back(scene.Space(shape.state));
				ToLive(shape);
			}
		}
		[[nodiscard]] const std::vector<Sphere>& Lost() const { return lost_; }
		/// Shapes selected in this frame, by whatever.
		[[nodiscard]] std::size_t Selected() const { return forwarded_.size(); }
		/// Right after a walk, for the shapes selected in this frame: whatever is looked into is still held by the scene.
		void LookAtStrays()
		{
			for (const std::uint32_t index : forwarded_) {
				auto& shape = shapes_[index];
				if (Handed(shape) != (shape.probeFrame != frame_ || shape.expected))
					shape.strayed |= !scene.Same(shape.object, shape.state) || !PathSame(shape.parent) || (shape.parent == 0 && FellAsleep(shape.object));
				else
					shape.strayed |= shape.attempt && !AboveSame(shape.parent);  // handed over by a walk that went another way than it does
			}
		}

		// ---- the draws ---------------------------------------------------------------------------------------------------------------

		/// After the walks. False: every draw of the light goes to its map of this frame.
		[[nodiscard]] bool PrepareDraws()
		{
			table_.clear();
			std::size_t count = 0;
			for (const std::uint32_t index : forwarded_)
				count += Handed(shapes_[index]);
			if (!count)
				return false;
			std::size_t size = 64;
			while (size < count * 2)
				size *= 2;
			table_.assign(size, kNone);
			for (const std::uint32_t index : forwarded_) {
				shapes_[index].drawn = false;
				if (!Handed(shapes_[index]))
					continue;
				std::size_t at = Hash(shapes_[index].object) & (size - 1);
				while (table_[at] != kNone)
					at = (at + 1) & (size - 1);
				table_[at] = index;
			}
			return true;
		}
		/// Draws for the kept map are coming (else at most the self-check's).
		[[nodiscard]] bool Paints() const
		{
			return std::any_of(forwarded_.begin(), forwarded_.end(), [this](std::uint32_t a_index) { return Handed(shapes_[a_index]) && shapes_[a_index].probeFrame != frame_; });
		}
		enum class Target : std::uint8_t
		{
			kFrame,  ///< the light's map of this frame
			kKept,   ///< its kept map
			kProbe   ///< the self-check's map
		};
		/// Where an object's draw goes. Drawn() says that it went there.
		Target OnDraw(Object a_object)
		{
			draw_ = kNone;
			if (table_.empty())
				return Target::kFrame;
			for (std::size_t at = Hash(a_object) & (table_.size() - 1); table_[at] != kNone; at = (at + 1) & (table_.size() - 1)) {
				auto& shape = shapes_[table_[at]];
				if (shape.object != a_object)
					continue;
				draw_ = table_[at];
				if (shape.kind == Kind::kLive && !shape.attempt)
					return Target::kFrame;  // it changed, or the light reaches it now, since it was selected
				return shape.probeFrame == frame_ ? Target::kProbe : Target::kKept;
			}
			return Target::kFrame;
		}
		void Drawn()
		{
			if (draw_ != kNone)
				shapes_[draw_].drawn = true;
		}
		/// What the draws of a frame said about the record.
		struct Finish
		{
			std::vector<std::uint32_t> odd;  ///< probes that were not drawn as recorded though nothing about them changed
			std::uint32_t overlooked = 0;    ///< nodes the walk goes on below though it had turned back at them and nothing changed
			std::string changed;             ///< what changed about a probe after it was compared: the self-check's round means nothing
		};
		/// After the light's last draw of the frame. Other threads of the game write to the scene while a light is compared, walked and drawn (the
		/// main view's walk: fades, levels of detail, a switch node's child). What did not come out as recorded is live from the next frame on, and
		/// its place in the kept map is cleared.
		void FinishDraws(Finish& o_finish)
		{
			o_finish.overlooked = overlooked_;
			for (const std::uint32_t index : forwarded_) {
				auto& shape = shapes_[index];
				const bool handed = Handed(shape), changed = handed && (shape.changedFrame == frame_ || !scene.Same(shape.object, shape.state));
				if (shape.probeFrame == frame_) {
					if (changed)
						o_finish.changed = scene.Difference(shape.object, shape.state);
					else if (shape.strayed)
						o_finish.changed = "something above the object";
					else if (handed != shape.expected || (handed && shape.drawn != shape.expectedDraw))
						o_finish.odd.push_back(index);
					continue;
				}
				if (changed) {
					// It was drawn as it was, as it is, or not at all.
					pending_.push_back(scene.Space(shape.state));
					pending_.push_back(scene.SpaceNow(shape.object));
				}
				if (shape.kind == Kind::kLive && shape.attempt) {
					if (changed) {
						shape.settle.Moved(now_, frame_);
						shape.tries = 0;
					} else if (shape.strayed || (shape.tries && handed && shape.drawn)) {  // or not as the last time: once more, from nothing
						if (handed && shape.drawn)
							pending_.push_back(scene.Space(shape.state));
						shape.tries = 0;
					} else if (handed && shape.drawn) {
						ToStill(shape, true, Casts::kYes);
					} else {
						// Not reached or not casting: taken for that only if it comes out the same several times.
						if (std::exchange(shape.triedHanded, handed) != handed)
							shape.tries = 0;
						if (++shape.tries >= kTries)
							ToStill(shape, handed, Casts::kNo);
					}
				} else if (shape.kind == Kind::kStill) {
					if (handed && !changed && shape.drawn) {
						shape.casts = Casts::kYes;
						continue;
					}
					if (!shape.whole)
						pending_.push_back(scene.Space(shape.state));  // part of its image was cleared, the rest is still there
					ToLive(shape);
				}
			}
			forwarded_.clear();
			table_.clear();
		}

		// ---- looking at it -----------------------------------------------------------------------------------------------------------

		[[nodiscard]] const std::vector<Node>& Nodes() const { return nodes_; }
		[[nodiscard]] const std::vector<Shape>& Shapes() const { return shapes_; }
		[[nodiscard]] Counts Count() const
		{
			Counts counts;
			for (const auto& node : nodes_)
				counts.nodes += node.kind != Kind::kDead && node.object;
			for (const auto& shape : shapes_) {
				if (shape.kind == Kind::kStill && shape.reached) {
					++counts.still;
					counts.casting += shape.casts == Casts::kYes;
					counts.unmeasured += !scene.Measured(shape.state);
				} else if (shape.kind == Kind::kLive && !shape.always && shape.passFrame == frame_) {
					++counts.moving;
				}
			}
			counts.unkept = unkept_;
			return counts;
		}
		/// Still shapes with an image in the kept map.
		[[nodiscard]] std::uint32_t Casting() const
		{
			return static_cast<std::uint32_t>(std::count_if(shapes_.begin(), shapes_.end(), [this](const Shape& a_shape) { return InKeptMap(a_shape) && a_shape.casts == Casts::kYes; }));
		}
		/// The still shapes (their indices) in the kept map that can touch a rectangle.
		template <class Visit>
		void ForEachIn(const Rect& a_rect, const Map& a_map, std::uint32_t a_mapSerial, const Visit& a_visit)
		{
			for (std::uint32_t i = 0; i < shapes_.size(); ++i)
				if (InKeptMap(shapes_[i]) && Touches(i, std::span(&a_rect, 1), a_map, a_mapSerial))
					a_visit(i);
		}
		/// How this light's walk reads the scene (Scene's own settings).
		Scene scene;

	private:
		static constexpr std::uint32_t kAhead = 12, kAheadNew = 6;
		static constexpr std::size_t kMostReserved = 8192;   ///< entries; more than that is made room for as it comes
		static constexpr std::size_t kLeastWaste = 4096, kMostMoved = 65536;  ///< Tidy
		static constexpr std::uint8_t kRevisits = 3;         ///< a change by another thread during one of them is made good by the next
		static constexpr std::uint8_t kTries = 3;            ///< the same for a shape that is not drawn
		static constexpr std::uint32_t kReconsider = 4;      ///< frames between two looks at whether a shape may be still now

		struct Watch
		{
			Object object{};
			std::uint32_t parent = kNone, slot = 0;
		};

		// A kid's entry: 0 none (the walk was not at it), 1 hidden and watched, else index * 2 + 2 (node) or + 3 (shape).
		static constexpr std::uint32_t kWatched = 1, kFirstRef = 2;
		static std::uint32_t RefNode(std::uint32_t a_index) { return a_index * 2 + 2; }
		static std::uint32_t RefShape(std::uint32_t a_index) { return a_index * 2 + 3; }
		static bool IsShape(std::uint32_t a_ref) { return a_ref >= kFirstRef && a_ref & 1; }
		static std::uint32_t Index(std::uint32_t a_ref) { return (a_ref - 2) >> 1; }
		static std::size_t Hash(Object a_object)
		{
			auto h = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(a_object)) >> 4;
			h *= 0x9E3779B97F4A7C15ull;
			return static_cast<std::size_t>(h >> 32);
		}

		[[nodiscard]] bool Handed(const Shape& a_shape) const { return a_shape.passFrame == frame_; }
		[[nodiscard]] bool InKeptMap(const Shape& a_shape) const { return a_shape.kind == Kind::kStill && a_shape.reached && a_shape.casts != Casts::kNo; }
		bool Touches(std::uint32_t a_index, std::span<const Rect> a_rects, const Map& a_map, std::uint32_t a_mapSerial)
		{
			auto& shape = shapes_[a_index];
			if (const std::uint32_t space = scene.SpaceVersion(shape.state); shape.footprintOf != a_mapSerial || shape.footprintSpace != space) {
				shape.footprintOf = a_mapSerial;
				shape.footprintSpace = space;
				shape.footprint = a_map.Of(scene.Space(shape.state));
			}
			const auto& footprint = shape.footprint;
			bool touches = footprint.anywhere;
			for (std::uint8_t f = 0; f < footprint.count && !touches; ++f)
				for (const auto& rect : a_rects)
					touches |= footprint.rects[f].Overlaps(rect);
			return touches;
		}

		void Forward(std::uint32_t a_shape)
		{
			auto& shape = shapes_[a_shape];
			if (shape.forwardFrame == frame_)
				return;
			shape.forwardFrame = frame_;
			shape.whole = shape.strayed = false;
			forwarded_.push_back(a_shape);
			for (std::uint32_t node = shape.parent; node != kNone && nodes_[node].forwardFrame != frame_; node = nodes_[node].parent)
				nodes_[node].forwardFrame = frame_;
		}
		/// Another thread has hidden the entry that is asked whether it is hidden, since the roots were made out.
		[[nodiscard]] bool FellAsleep(Object a_root) const { return !asleep_ && a_root == asked_ && Scene::Hidden(a_root); }
		/// No node from a_node upwards changed since it was compared.
		bool AboveSame(std::uint32_t a_node) const
		{
			for (; a_node != 0; a_node = nodes_[a_node].parent)
				if (nodes_[a_node].kind != Kind::kOpen || !scene.Same(nodes_[a_node].object, nodes_[a_node].state) || (nodes_[a_node].parent == 0 && FellAsleep(nodes_[a_node].object)))
					return false;
			return true;
		}
		/// Nothing about a node and those above it explains another walk than the last one: none is revisited, none changed since it was compared,
		/// and the walk went on below the same ones. (A bound that changed explains it only by that: some change in every frame.)
		bool PathSame(std::uint32_t a_node) const
		{
			for (; a_node != 0; a_node = nodes_[a_node].parent) {
				const auto& node = nodes_[a_node];
				if (node.kind != Kind::kOpen || node.revisitFrame == frame_ || node.turnedFrame == frame_ || !scene.Same(node.object, node.state) || (node.parent == 0 && FellAsleep(node.object)))
					return false;
			}
			return nodes_[0].revisitFrame != frame_;
		}
		/// a_node and everything above it: a_change more reasons to walk there.
		void AddLive(std::uint32_t a_node, int a_change)
		{
			for (; a_node != kNone; a_node = nodes_[a_node].parent)
				nodes_[a_node].liveBelow += static_cast<std::uint32_t>(a_change);
		}
		/// The walk has to come to a node, kRevisits times, however many frames that takes.
		void SetUnknown(std::uint32_t a_node)
		{
			nodes_[a_node].looks = kRevisits;
			if (std::exchange(nodes_[a_node].known, false))
				AddLive(a_node, 1);
		}
		void ToLive(Shape& io_shape)
		{
			io_shape.kind = Kind::kLive;
			io_shape.reached = io_shape.attempt = false;
			io_shape.casts = Casts::kUnknown;
			io_shape.tries = 0;
			io_shape.settle.Moved(now_, frame_);
			AddLive(io_shape.parent, 1);
		}
		void ToStill(Shape& io_shape, bool a_reached, Casts a_casts)
		{
			io_shape.kind = Kind::kStill;
			io_shape.reached = a_reached;
			io_shape.casts = a_casts;
			io_shape.attempt = false;
			io_shape.tries = 0;
			AddLive(io_shape.parent, -1);
		}

		void ReadShape(Shape& io_shape)
		{
			scene.Read(io_shape.object, io_shape.state, io_shape.parent == 0);
			io_shape.footprintOf = 0;
			io_shape.measured = false;
		}

		// ---- entries -----------------------------------------------------------------------------------------------------------------

		/// Only while the scene is compared: an image that leaves the kept map is cleared in this frame.
		void KillShape(std::uint32_t a_index)
		{
			auto& shape = shapes_[a_index];
			if (shape.kind == Kind::kDead)
				return;
			if (shape.kind == Kind::kLive)
				AddLive(shape.parent, -1);
			if (InKeptMap(shape))
				dirty_.push_back(scene.Space(shape.state));
			shape.kind = Kind::kDead;
			shape.state = {};
			freeShapes_.push_back(a_index);
		}
		void KillContents(std::uint32_t a_index)
		{
			const std::uint32_t kids = nodes_[a_index].kids, count = nodes_[a_index].kidCount;
			for (std::uint32_t k = 0; k < count; ++k) {
				Kill(kidRefs_[kids + k]);
				kidRefs_[kids + k] = 0;
			}
			nodes_[a_index].kidCount = 0;
		}
		void Kill(std::uint32_t a_ref)
		{
			if (a_ref < kFirstRef)
				return;
			if (IsShape(a_ref))
				return KillShape(Index(a_ref));
			const std::uint32_t index = Index(a_ref);
			if (nodes_[index].kind == Kind::kDead)
				return;
			KillContents(index);
			if (nodes_[index].kind == Kind::kForeign)
				AddLive(nodes_[index].parent, -1);
			else if (!nodes_[index].known)
				AddLive(index, -1);
			nodes_[index].kind = Kind::kDead;
			nodes_[index].state = {};
			if (holes_.size() * 64 <= index)
				holes_.resize(nodes_.size() / 64 + 1);
			holes_[index / 64] |= 1ull << index % 64;
		}
		/// An entry that does not fit its object any more goes; the walk makes another one. a_hidden: when the object is shown again.
		void Drop(std::uint32_t a_ref, bool a_hidden)
		{
			const bool shape = IsShape(a_ref);
			const std::uint32_t parent = shape ? shapes_[Index(a_ref)].parent : nodes_[Index(a_ref)].parent;
			const auto& node = nodes_[parent];
			std::uint32_t slot = 0;
			while (slot < node.kidCount && kidRefs_[node.kids + slot] != a_ref)
				++slot;
			Kill(a_ref);
			if (slot == node.kidCount)
				return;
			kidRefs_[node.kids + slot] = a_hidden ? kWatched : 0;
			if (a_hidden)
				watches_.push_back({ kidObjects_[node.kids + slot], parent, slot });
			else
				SetUnknown(parent);
		}

		std::uint32_t NewEntry(Object a_object, std::uint32_t a_parent, bool a_nested)
		{
			const bool isShape = Scene::IsShape(a_object);
			const std::uint8_t unkept = a_nested ? kNested : scene.Unkept(a_object, isShape);
			if (!isShape) {
				if (!unkept)
					return RefNode(NewNode(a_object, a_parent));
				const std::uint32_t index = NodeHole(a_object, a_parent);
				nodes_[index].kind = Kind::kForeign;
				nodes_[index].always = unkept;
				scene.ReadClass(a_object, nodes_[index].state);
				AddLive(a_parent, 1);
				return RefNode(index);
			}
			std::uint32_t index = static_cast<std::uint32_t>(shapes_.size());
			if (freeShapes_.empty()) {
				shapes_.emplace_back();
			} else {
				index = freeShapes_.back();
				freeShapes_.pop_back();
				shapes_[index] = {};
			}
			auto& shape = shapes_[index];
			shape.object = a_object;
			shape.parent = a_parent;
			shape.always = unkept;
			shape.settle.Moved(now_, frame_);
			if (unkept)
				scene.ReadClass(a_object, shape.state);
			else
				ReadShape(shape);
			if (full_ && !unkept) {
				shape.kind = Kind::kStill;  // there is no kept map yet: what moves shows itself before there is one
			} else {
				shape.kind = Kind::kLive;
				AddLive(a_parent, 1);
			}
			return RefShape(index);
		}
		/// A new node in a hole or at the end; its index is above its parent's (Verify's order). The first hole there is: a walk comes to parents
		/// first, so what comes back below a node is put where it was, one after the other.
		std::uint32_t NodeHole(Object a_object, std::uint32_t a_parent)
		{
			std::uint32_t index = static_cast<std::uint32_t>(nodes_.size());
			const std::uint32_t from = a_parent + 1;
			for (std::size_t word = from / 64; word < holes_.size(); ++word) {
				const std::uint64_t free = holes_[word] & (word == from / 64 ? ~0ull << from % 64 : ~0ull);
				if (!free)
					continue;
				index = static_cast<std::uint32_t>(word * 64) + static_cast<std::uint32_t>(std::countr_zero(free));
				holes_[word] &= ~(1ull << index % 64);
				break;
			}
			if (index == nodes_.size())
				nodes_.emplace_back();
			Node node;
			node.kids = nodes_[index].kids, node.kidRoom = nodes_[index].kidRoom;  // the hole's room for children stays its own
			node.object = a_object;
			node.parent = a_parent;
			nodes_[index] = std::move(node);
			return index;
		}
		std::uint32_t NewNode(Object a_object, std::uint32_t a_parent)
		{
			const std::uint32_t index = NodeHole(a_object, a_parent);
			nodes_[index].kind = Kind::kOpen;
			scene.Read(a_object, nodes_[index].state, a_parent == 0);
			nodes_[index].bound = Scene::BoundOf(a_object);
			const std::span<const Object> kids = Scene::Kids(a_object);
			const std::uint32_t range = KidRange(index, static_cast<std::uint32_t>(kids.size()));
			std::copy(kids.begin(), kids.end(), kidObjects_.begin() + range);
			std::fill_n(kidRefs_.begin() + range, kids.size(), 0u);
			nodes_[index].kidCount = static_cast<std::uint32_t>(kids.size());
			nodes_[index].revisits = kRevisits;
			SetUnknown(index);
			return index;
		}
		/// The node's range in the lists of children, with room for a_count: the old one, or its contents moved to a larger one.
		std::uint32_t KidRange(std::uint32_t a_index, std::uint32_t a_count)
		{
			auto& node = nodes_[a_index];
			if (a_count <= node.kidRoom)
				return node.kids;
			const std::uint32_t kids = static_cast<std::uint32_t>(kidObjects_.size());
			kidWaste_ += node.kidRoom;
			node.kidRoom = a_count + a_count / 4 + 4;
			kidObjects_.resize(kidObjects_.size() + node.kidRoom);
			kidRefs_.resize(kidObjects_.size());
			std::copy_n(kidObjects_.begin() + node.kids, node.kidCount, kidObjects_.begin() + kids);
			std::copy_n(kidRefs_.begin() + node.kids, node.kidCount, kidRefs_.begin() + kids);
			return node.kids = kids;
		}

		// ---- comparing ---------------------------------------------------------------------------------------------------------------

		/// Which roots hang below another one. The nodes above a root exist as long as it hangs there.
		void FindNested(std::span<const Object> a_roots, bool a_changed)
		{
			if (a_changed) {
				sortedRoots_.assign(a_roots.begin(), a_roots.end());
				std::sort(sortedRoots_.begin(), sortedRoots_.end(), std::less<Object>{});
				rootNested_.resize(a_roots.size());
			}
			nestedRoots_ = 0;
			for (std::size_t k = 0; k < a_roots.size(); ++k) {
				Object above = Scene::Parent(a_roots[k]);
				for (int level = 0; above && level < 256 && !std::binary_search(sortedRoots_.begin(), sortedRoots_.end(), above, std::less<Object>{}); ++level)
					above = Scene::Parent(above);
				rootNested_[k] = above != Object{};
				nestedRoots_ += rootNested_[k];
			}
		}
		/// The roots are the engine's, made anew for this frame: who left is taken out and who came is walked to in this very frame.
		void CheckRoots(std::span<const Object> a_roots)
		{
			const std::uint32_t kids = nodes_[0].kids, count = nodes_[0].kidCount;
			const bool changed = a_roots.size() != count || std::memcmp(a_roots.data(), kidObjects_.data() + kids, a_roots.size_bytes()) != 0;
			if (changed) {
				ChangeKids(0, a_roots);
				SetUnknown(0);
			}
			FindNested(a_roots, changed);
			for (std::uint32_t k = 0; k < nodes_[0].kidCount; ++k)
				if (const std::uint32_t ref = kidRefs_[nodes_[0].kids + k];
					ref >= kFirstRef && ((IsShape(ref) ? shapes_[Index(ref)].always : nodes_[Index(ref)].always) == kNested) != (rootNested_[k] != 0))
					Drop(ref, false);
			if (nodes_[0].revisits) {
				nodes_[0].revisitFrame = frame_;
				touched_ = true;
			}
		}

		void CheckNode(std::uint32_t a_index)
		{
			auto* node = &nodes_[a_index];
			if (node->kind == Kind::kDead)
				return;
			if (node->parent != 0 && Scene::Hidden(node->object))
				return Drop(RefNode(a_index), true);
			if (node->kind == Kind::kForeign) {
				// One that is so for what its walk did (foreign) is given another chance: the list may have changed around that walk.
				if (!scene.SameClass(node->object, node->state) || (node->foreign && (frame_ + a_index) % kReconsider == 0))
					Drop(RefNode(a_index), false);
				return;
			}
			if (node->foreign) {
				KillContents(a_index);
				if (!node->known)
					AddLive(a_index, -1);
				node->known = true;
				node->kind = Kind::kForeign;
				node->always = kOwnWalk;
				AddLive(node->parent, 1);
				return;
			}
			if (!scene.Same(node->object, node->state)) {
				if (Scene::IsShape(node->object) || scene.Unkept(node->object))
					return Drop(RefNode(a_index), false);
				scene.Read(node->object, node->state, node->parent == 0);
				node->revisits = kRevisits;
				SetUnknown(a_index);
			}
			const Sphere bound = Scene::BoundOf(node->object);
			if (std::memcmp(&bound, &node->bound, sizeof(bound)) != 0) {
				node->bound = bound;
				node->boundFrame = frame_;
				touched_ = true;
				SetUnknown(a_index);
			}
			const std::span<const Object> kids = Scene::Kids(node->object);
			if (kids.size() != node->kidCount || (!kids.empty() && std::memcmp(kids.data(), kidObjects_.data() + node->kids, kids.size_bytes()) != 0)) {
				ChangeKids(a_index, kids);
				node = &nodes_[a_index];
				if (Scene::ByPlace(node->state))  // another child may be in the place the walk goes to
					node->revisits = kRevisits;
				SetUnknown(a_index);
			}
			if (node->revisits || nodes_[node->parent].revisitFrame == frame_) {
				node->revisitFrame = frame_;
				touched_ = true;
			}
		}

		/// The list of children changed: who left is taken out, who came has no entry, who only moved in the list keeps it.
		void ChangeKids(std::uint32_t a_index, std::span<const Object> a_kids)
		{
			const std::uint32_t oldCount = nodes_[a_index].kidCount, count = static_cast<std::uint32_t>(a_kids.size());
			const std::uint32_t kids = KidRange(a_index, count);
			moved_.clear();
			came_.clear();
			for (std::uint32_t k = 0; k < std::max(oldCount, count); ++k) {
				const Object before = k < oldCount ? kidObjects_[kids + k] : Object{}, after = k < count ? a_kids[k] : Object{};
				if (before == after && k < oldCount)
					continue;  // its entry, or its watch, stays
				if (before && kidRefs_[kids + k] >= kFirstRef)
					moved_.push_back({ before, kidRefs_[kids + k] });
				if (k < count) {
					kidObjects_[kids + k] = after;
					kidRefs_[kids + k] = 0;
					if (after)
						came_.push_back({ after, k });
				}
			}
			nodes_[a_index].kidCount = count;
			std::sort(moved_.begin(), moved_.end(), [](const Found& a_left, const Found& a_right) { return std::less<Object>{}(a_left.object, a_right.object); });
			for (const auto& came : came_) {
				const auto it = std::lower_bound(moved_.begin(), moved_.end(), came.object, [](const Found& a_left, Object a_right) { return std::less<Object>{}(a_left.object, a_right); });
				if (it != moved_.end() && it->object == came.object)
					kidRefs_[kids + came.ref] = std::exchange(it->ref, 0u);
			}
			for (const auto& gone : moved_)
				Kill(gone.ref);
		}

		/// A hidden child is watched for being shown.
		void CheckWatch(std::uint32_t& io_index)
		{
			const Watch watch = watches_[io_index];
			const auto& parent = nodes_[watch.parent];
			const std::uint32_t at = parent.kids + watch.slot;
			const bool current = parent.kind == Kind::kOpen && watch.slot < parent.kidCount && kidObjects_[at] == watch.object && kidRefs_[at] == kWatched;
			if (current && Scene::Hidden(watch.object))
				return;
			watches_[io_index--] = watches_.back();
			watches_.pop_back();
			if (current) {
				kidRefs_[at] = 0;
				SetUnknown(watch.parent);
			}
		}

		void CheckShape(std::uint32_t a_index)
		{
			auto& shape = shapes_[a_index];
			if (shape.kind == Kind::kDead)
				return;
			if (shape.parent != 0 && Scene::Hidden(shape.object))
				return Drop(RefShape(a_index), true);
			if (shape.always) {
				if (!scene.SameClass(shape.object, shape.state))
					return Drop(RefShape(a_index), false);
				if (shape.always == kNested || (frame_ + a_index) % kReconsider)
					return;
				if ((shape.always = scene.Unkept(shape.object)) == kMayBeStill) {
					ReadShape(shape);
					shape.settle.Moved(now_, frame_);
				}
				return;
			}
			if (!scene.Same(shape.object, shape.state)) {
				if (!Scene::IsShape(shape.object))
					return Drop(RefShape(a_index), false);
				if (shape.kind == Kind::kStill) {
					if (InKeptMap(shape))
						dirty_.push_back(scene.Space(shape.state));
					ToLive(shape);
				}
				shape.settle.Moved(now_, frame_);
				shape.attempt = false;
				shape.tries = 0;
				if ((shape.always = scene.Unkept(shape.object)) == kMayBeStill)
					ReadShape(shape);
				else
					scene.ReadClass(shape.object, shape.state);
				return;
			}
			if (!shape.measured)
				shape.measured = scene.Measure(shape.object, shape.state);
			if (shape.kind == Kind::kLive) {
				shape.attempt = !full_ && shape.settle.Done(now_, frame_);
				if (shape.attempt)
					Forward(a_index);
				else if (full_ && shape.settle.Done(now_, frame_))
					ToStill(shape, false, Casts::kUnknown);
			}
		}

		// ---- the walk ----------------------------------------------------------------------------------------------------------------

		void ToRoots()
		{
			at_ = 0;
			shape_ = kNone;
			cursor_ = 0;
			free_ = 0;
			revisit_ = false;
			rootSeen_.assign(nodes_[0].kidCount, false);
		}
		std::uint32_t FindSlot(Object a_object)
		{
			const auto& node = nodes_[at_];
			for (int pass = 0; pass < 2; ++pass) {
				for (; cursor_ < node.kidCount; ++cursor_)
					if (kidObjects_[node.kids + cursor_] == a_object)
						return node.kids + cursor_++;
				cursor_ = 0;  // not in the list's order: once more from the start
			}
			return kNone;
		}
		/// The walk comes back from a node.
		void Close(std::uint32_t a_index)
		{
			auto& node = nodes_[a_index];
			const bool entered = node.enteredFrame == frame_;
			if (second_) {
				node.open |= entered;
				return;
			}
			// What decides may be changed by another thread while the walk is at it, and back again: it has to come out the same several times.
			if (std::exchange(node.open, entered) != entered) {
				node.turnedFrame = frame_;
				node.revisits = kRevisits;
				SetUnknown(a_index);
			}
			if (!node.known || node.revisitFrame == frame_)  // hidden children are not come to: watched for being shown
				for (std::uint32_t k = 0; k < node.kidCount; ++k)
					if (const Object kid = kidObjects_[node.kids + k]; kid && !kidRefs_[node.kids + k] && Scene::Hidden(kid)) {
						kidRefs_[node.kids + k] = kWatched;
						watches_.push_back({ kid, a_index, k });
					}
			node.revisits -= node.revisits != 0;
			node.looks -= node.looks != 0;
			if (!node.known && !node.revisits && !node.looks) {
				node.known = true;
				AddLive(a_index, -1);
			}
		}

		struct Found
		{
			Object object{};
			std::uint32_t ref = 0;
		};
		static inline std::size_t mostNodes_ = 2048, mostShapes_ = 2048, mostKids_ = 8192;
		std::vector<Node> nodes_;
		std::vector<Shape> shapes_;
		std::vector<Object> kidObjects_;
		std::vector<std::uint32_t> kidRefs_;
		std::vector<Watch> watches_;
		std::vector<Object> sortedRoots_;
		std::vector<std::uint8_t> rootNested_, rootSeen_;  // by place in the list of roots; the second: in this walk
		std::uint32_t nestedRoots_ = 0;
		Object asked_{};  // Roots
		bool asleep_ = false;
		std::vector<Sphere> dirty_, pending_, lost_;  // pending_: for the next frame; lost_: found by the walk of this one
		std::vector<std::uint32_t> forwarded_;        // shapes the walk goes to for a map of ours in this frame
		std::vector<std::uint32_t> table_;            // those handed over, by object, open addressing
		std::vector<Found> moved_, came_;             // came_: ref is the place in the list
		std::vector<std::uint64_t> holes_;  // a bit for each place in nodes_ that has no node
		std::vector<std::uint32_t> freeShapes_;
		std::size_t kidWaste_ = 0;          // room for children that belongs to no place any more
		std::array<std::uint32_t, kUnkeptCodes> unkept_{};
		std::uint32_t frame_ = 0, mark_ = 0;
		double now_ = 0.0;
		bool touched_ = false;  // a node's bound changed, or one is revisited
		std::uint32_t overlooked_ = 0;
		// the walk
		bool full_ = false, second_ = false, revisit_ = false, disagrees_ = false;
		std::uint8_t free_ = 0;  // below a foreign node: why it is one
		std::uint32_t at_ = kNone, cursor_ = 0, shape_ = kNone, draw_ = kNone;
	};

	/// Why a light is drawn the game's way in a frame.
	enum class Reason : std::uint8_t
	{
		// the caller's
		kOff,
		kNotInstalled,
		kOtherScene,    ///< a menu's 3D
		kUnreadable,    ///< no camera, no scene, an unexpected layout
		kFailedCheck,   ///< the self-check found a difference: until the player is somewhere else
		// what ended its record, for as long as there is none: until its view has been the same for kSteadySeconds after that
		kNewLight,      ///< it has just come, or come back after a while
		kResumed,       ///< one of the caller's reasons, or a failed check, does not hold any more
		kViewChanges,   ///< its position, direction or radius changed (always for a carried torch)
		kRoomsChange,   ///< what it sees through the doors changed, nothing else
		kSceneChanges,  ///< its walk starts from nothing it started from before
		kMapSize,       ///< the engine's maps have another size or format
		kMapTaken,      ///< its kept map went to a light that is drawn now
		kTooLarge,      ///< it reaches more objects than are kept (kLargeSeconds)
		kContradicted,  ///< the engine's walk did not start from where it was to start
		kNotDrawn,      ///< the game walked it and did not draw it
		kMissedWrites,  ///< it was not walked while meshes or textures were rewritten
		kNothingCasts,  ///< nothing came to be drawn into its kept map (kNothingSeconds)
		// on the way
		kWaitsTurn,     ///< one light at a time is recorded or given its kept map
		kWatching,      ///< recorded a moment ago
		kNoFreeMap,     ///< as many lights as there may be kept maps have theirs
		kNoMemory,      ///< a kept map could not be made
		kCount
	};
	/// The reasons that are the caller's, and a failed check.
	constexpr bool IsRefusal(Reason a_why) { return a_why <= Reason::kFailedCheck; }

	/**
	 * @brief One light: when its record and its kept map are made and used, and what this frame does with them.
	 *
	 * A light whose view does not change is recorded while the game draws it as ever (kWatching), then gets its kept map. Everything else is
	 * drawn as the game draws it (kPlain). `Key` is what the map depends on besides the objects; it is compared bytewise, and its member `rooms`
	 * is what the light sees through the doors.
	 */
	template <class Scene, class Key>
	class LightCache
	{
	public:
		using Rec = Record<Scene>;
		using Object = typename Scene::Object;

		enum class State : std::uint8_t
		{
			kPlain,
			kWatching,
			kKept
		};
		enum class Walk : std::uint8_t
		{
			kPlain,   ///< the engine's own
			kRecord,  ///< the engine's own, recorded
			kPruned   ///< only where there is something to do
		};
		enum class Next : std::uint8_t
		{
			kDone,
			kMore,  ///< walk again, with the record: more shapes have to be drawn
			kWhole  ///< walk again, without it: nothing of this frame's plan holds
		};
		struct Plan
		{
			Walk walk = Walk::kPlain;
			bool kept = false;       ///< the kept map is part of this frame's map
			bool paintAll = false;   ///< it is cleared and drawn as a whole
			std::vector<Rect> clear; ///< else these parts of it
		};

		/// The view has to stay the same this long before a record is made; then this many frames of watching (what moves is found before it
		/// gets into the map).
		static constexpr double kSteadySeconds = 0.5, kNothingSeconds = 3.0, kLargeSeconds = 30.0;
		static constexpr std::uint32_t kSteadyFrames = 8, kWatchFrames = 8;
		/// Changed parts are drawn one by one up to this many, and up to this share of the map in all.
		static constexpr std::size_t kMostRects = 24;
		static constexpr double kMostShare = 0.35;

		/// Before the light's scene walk. a_mark: the bit Scene::Mark sets. a_mayBegin: this light may be recorded or draw its first whole kept
		/// map now; a light that needs it waits.
		/// a_roots: RootsOf.
		Plan& Begin(const Key& a_key, const Roots<Object>& a_roots, std::uint32_t a_frame, double a_now, std::uint32_t a_mark, bool a_mayBegin)
		{
			plan_.walk = Walk::kPlain;
			plan_.kept = plan_.paintAll = false;
			plan_.clear.clear();
			lastFrame = a_frame;
			lastNow = a_now;
			waits_ = first_ = false;
			const auto& roots = a_roots.each;
			const bool other = std::none_of(roots.begin(), roots.end(), [this](Object a_root) { return std::find(roots_.begin(), roots_.end(), a_root) != roots_.end(); });
			roots_.assign(roots.begin(), roots.end());
			if (other || std::memcmp(&a_key, &key_, sizeof(Key)) != 0) {
				Reason why = keyed_ ? Reason::kSceneChanges : Reason::kNewLight;
				if (!other) {
					Key rooms = key_;
					rooms.rooms = a_key.rooms;
					why = std::memcmp(&a_key, &rooms, sizeof(Key)) == 0 ? Reason::kRoomsChange : Reason::kViewChanges;
				}
				key_ = a_key;
				keyed_ = true;
				Restart(a_now, a_frame, why);
			}
			if (state_ == State::kPlain) {
				const double wait = why_ == Reason::kTooLarge ? kLargeSeconds : why_ == Reason::kNothingCasts ? kNothingSeconds : kSteadySeconds;
				if (a_now - since_ < wait || a_frame - sinceFrame_ < kSteadyFrames)
					return plan_;
				waits_ = !a_mayBegin;
				if (a_mayBegin) {
					record.Begin(a_roots, a_frame, a_now);
					record.BeginWalk(true);
					plan_.walk = Walk::kRecord;
					state_ = State::kWatching;
					sinceFrame_ = a_frame;
				}
				return plan_;
			}
			const bool watched = a_frame - sinceFrame_ >= kWatchFrames;
			first_ = state_ == State::kWatching && watched && a_mayBegin;
			waits_ = state_ == State::kWatching && watched && !a_mayBegin;
			const bool full = state_ == State::kWatching && !first_;
			if (!record.Verify(a_roots, a_frame, a_now, a_mark, full)) {
				Restart(a_now, a_frame, Reason::kContradicted);
				return plan_;
			}
			if (record.TooLarge()) {
				Restart(a_now, a_frame, Reason::kTooLarge);
				return plan_;
			}
			record.BeginWalk(full);
			if (full) {
				plan_.walk = Walk::kRecord;
				record.Tidy(true);
				return plan_;
			}
			if (first_) {
				PaintAll();
				record.Start();
			} else {
				Clear(record.Dirty());
			}
			record.Tidy(plan_.paintAll);
			state_ = State::kKept;
			plan_.kept = true;
			plan_.walk = Walk::kPruned;
			return plan_;
		}
		/// After the walk Begin asked for.
		Next AfterWalk()
		{
			if (plan_.walk == Walk::kPlain)
				return Next::kDone;
			record.EndWalk();
			const bool pruned = plan_.walk == Walk::kPruned;
			if (record.Empty() || record.Disagrees()) {
				Restart(lastNow, lastFrame, Reason::kContradicted);
				return pruned ? Next::kWhole : Next::kDone;
			}
			if (!pruned) {
				if (sinceFrame_ == lastFrame)
					record.NoteSize();
				return Next::kDone;
			}
			record.Reconcile();
			if (record.Lost().empty() || plan_.paintAll)
				return Next::kDone;
			record.ReleaseProbes();
			const std::size_t selected = record.Selected();
			Clear(record.Lost());
			if (record.Selected() == selected)
				return Next::kDone;
			record.BeginSecondWalk();
			return Next::kMore;
		}
		/// After the walk kMore asked for.
		void AfterSecondWalk()
		{
			record.EndWalk();
			record.LookAtStrays();
		}

		/// This light begins something in this frame that one light at a time does.
		[[nodiscard]] bool Begins() const { return (plan_.walk == Walk::kRecord && sinceFrame_ == lastFrame) || first_; }
		/// Why the light is drawn the game's way, if this frame's plan has no kept map.
		[[nodiscard]] Reason Why() const { return waits_ ? Reason::kWaitsTurn : state_ == State::kPlain ? why_ : Reason::kWatching; }
		/// The views the light was drawn with this frame.
		void SetMap(const Map& a_map)
		{
			if (std::memcmp(&a_map, &map_, sizeof(Map)) != 0) {
				map_ = a_map;
				++mapSerial_;
			}
		}
		/// Forgets the record; a plan made in this frame does not hold any more either.
		void Restart(double a_now, std::uint32_t a_frame, Reason a_why)
		{
			why_ = a_why;
			waits_ = first_ = false;
			record.Clear();
			plan_.walk = Walk::kPlain;
			plan_.kept = plan_.paintAll = false;
			plan_.clear.clear();
			state_ = State::kPlain;
			since_ = a_now;
			sinceFrame_ = a_frame;
			++restarts;
		}

		[[nodiscard]] State Now() const { return state_; }
		[[nodiscard]] const Plan& ThisFrame() const { return plan_; }
		[[nodiscard]] const Map& Views() const { return map_; }
		[[nodiscard]] std::uint32_t ViewsSerial() const { return mapSerial_; }

		Rec record;
		std::uint32_t lastFrame = 0;  ///< the last frame the light was walked in
		double lastNow = 0.0;
		std::uint32_t restarts = 0;   ///< counts records: what was found out about one says nothing about the next

	private:
		void PaintAll()
		{
			record.SelectAll();
			plan_.paintAll = true;
			plan_.clear.clear();
		}
		/// The parts of the kept map a few spaces cover are cleared and drawn again.
		void Clear(const std::vector<Sphere>& a_spaces)
		{
			for (const auto& sphere : a_spaces) {
				const Footprint footprint = map_.Of(sphere);
				if (footprint.anywhere)
					return PaintAll();
				plan_.clear.insert(plan_.clear.end(), footprint.rects, footprint.rects + footprint.count);
				if (plan_.clear.size() > kMostRects)
					Merge(plan_.clear);
				if (plan_.clear.size() > kMostRects)
					return PaintAll();
			}
			Merge(plan_.clear);
			std::int64_t area = 0;
			for (const auto& rect : plan_.clear)
				area += rect.Area();
			if (static_cast<double>(area) > kMostShare * map_.width * map_.height)
				return PaintAll();
			if (!plan_.clear.empty())
				record.SelectOverlapping(plan_.clear, map_, mapSerial_);
		}

		State state_ = State::kPlain;
		Reason why_ = Reason::kNewLight;
		bool keyed_ = false, waits_ = false, first_ = false;
		Plan plan_;
		Key key_{};
		std::vector<Object> roots_;
		Map map_{};
		std::uint32_t mapSerial_ = 1;
		double since_ = 0.0;
		std::uint32_t sinceFrame_ = 0;
	};
}
