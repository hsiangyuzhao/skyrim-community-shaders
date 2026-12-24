#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <vector>

/**
 * @brief What a light's shadow map holds, remembered: the part of LightShadowCache that knows no engine.
 *
 * Record is the tree of scene objects one light's scene walk went through, with everything that decides how an object looks in the light's map.
 * Every frame Verify() compares it with the scene. An object is either still (its image is in the light's kept map) or live (drawn every
 * frame). What changes becomes live in the frame it changes, and the area it covered in the kept map is reported to be drawn again; what
 * stayed the same long enough is taken back. The scene walk itself stays the engine's: Enter() only answers whether it goes on below an
 * object, and is told what it finds.
 *
 * LightCache is one light's state and its plan for the frame.
 *
 * `Scene` supplies the object type and how it is read (LightShadowCache.cpp: the engine's; tools/light_shadow_record_test.cpp: a model of it).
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

	/// How long something has to stay the same before it is taken as still: kFrames and kSeconds, doubled each time it moved again after that.
	struct Settle
	{
		static constexpr std::uint32_t kFrames = 30;
		static constexpr double kSeconds = 0.5;
		static constexpr double kMostSeconds = 600.0;

		double since = 0.0;
		std::uint32_t sinceFrame = 0;
		std::uint8_t strikes = 0;

		void Moved(double a_now, std::uint32_t a_frame)
		{
			since = a_now;
			sinceFrame = a_frame;
		}
		[[nodiscard]] bool Done(double a_now, std::uint32_t a_frame) const
		{
			return a_frame - sinceFrame >= kFrames && a_now - since >= std::min(std::ldexp(kSeconds, std::min<int>(strikes, 16)), kMostSeconds);
		}
	};

	template <class Scene>
	class Record
	{
	public:
		using Object = typename Scene::Object;
		static constexpr std::uint32_t kNone = UINT32_MAX;

		enum class Kind : std::uint8_t
		{
			kDead,
			kOpen,   ///< node: the walk went on below it; its children are recorded
			kShut,   ///< node: the walk ended at it (out of the light's reach); only itself and its children's list are watched
			kStill,  ///< shape
			kLive    ///< node (with all below it) or shape: walked and drawn every frame
		};
		enum class Casts : std::uint8_t
		{
			kUnknown,  ///< not in a kept map yet
			kYes,
			kNo  ///< the engine makes no shadow draw of it; it still has to be marked as lit
		};

		struct Node
		{
			Object object{};
			std::uint32_t parent = kNone;
			std::uint32_t kids = 0, kidCount = 0, kidRoom = 0;  ///< range in kidObjects_ / kidRefs_, and how far it may grow there
			std::uint32_t liveBelow = 0;           ///< live entries under it, itself excluded
			std::uint32_t forwardFrame = 0;
			Kind kind = Kind::kDead;
			bool always = false;     ///< live for good
			bool absorb = false;     ///< settled: recorded again on this frame's walk
			bool boundMoved = false;
			bool entered = false;    ///< the walk called for a child since the node was opened
			Settle settle;
			std::uint64_t signature = 0;
			Sphere bound;
			typename Scene::NodeState state;
		};
		struct Shape
		{
			Object object{};
			std::uint32_t parent = kNone;
			std::uint32_t forwardFrame = 0, probeFrame = 0, appendFrame = 0;
			Kind kind = Kind::kDead;
			Casts casts = Casts::kUnknown;
			bool always = false;
			bool absorb = false;
			bool reached = false;  ///< the walk hands it to the light (engine: BSShaderAccumulator gets it)
			bool drawn = false;    ///< a draw of it came while it was being drawn into a kept map
			std::uint32_t footprintOf = 0;
			Settle settle;
			Footprint footprint;
			typename Scene::ShapeState state;
		};

		struct Counts
		{
			std::uint32_t nodes = 0, still = 0, live = 0;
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
			found_.clear();
			freeNodes_.clear();
			freeShapes_.clear();
		}
		[[nodiscard]] bool Empty() const { return nodes_.empty(); }
		/// More than this is not kept.
		static constexpr std::size_t kMostEntries = 60000;
		[[nodiscard]] bool TooLarge() const { return nodes_.size() + shapes_.size() > kMostEntries || kidObjects_.size() > kMostEntries * 8; }

		/// Compares the record with the scene and marks every still shape the light reaches (Scene::Mark). False: the root is another one.
		/// What left the kept map is in Dirty().
		bool Verify(Object a_root, std::uint32_t a_frame, double a_now, std::uint32_t a_mark)
		{
			frame_ = a_frame;
			now_ = a_now;
			missed_ = 0;
			disagrees_ = false;
			dirty_.clear();
			forwarded_.clear();
			if (nodes_.empty() || nodes_[0].object != a_root || nodes_[0].kind != Kind::kOpen || !Scene::Same(a_root, nodes_[0].state))
				return false;
			// Parents come before their children, and a node's list of children is compared before any of them is looked at: whatever is read
			// here is held by its parent now.
			for (std::uint32_t i = 0; i < nodes_.size(); ++i) {
				if (i + kAhead < nodes_.size())
					Scene::PrefetchNode(nodes_[i + kAhead].object);
				CheckNode(i);
			}
			for (std::uint32_t i = 0; i < watches_.size(); ++i)
				CheckWatch(i);
			for (std::uint32_t i = 0; i < shapes_.size(); ++i) {
				if (i + kAhead < shapes_.size())
					Scene::PrefetchShape(shapes_[i + kAhead].object, shapes_[i + kAhead].state);
				CheckShape(i, a_mark);
			}
			return true;
		}
		/// The bounds of what the kept map still shows but the scene does not any more.
		[[nodiscard]] const std::vector<Sphere>& Dirty() const { return dirty_; }

		/// Still shapes that have to be drawn into the kept map in this frame: all, or those that touch a rectangle.
		void SelectAll()
		{
			for (std::uint32_t i = 0; i < shapes_.size(); ++i)
				if (InKeptMap(shapes_[i]))
					Forward(i);
		}
		void SelectOverlapping(std::span<const Rect> a_rects, const Map& a_map, std::uint32_t a_mapSerial)
		{
			for (std::uint32_t i = 0; i < shapes_.size(); ++i) {
				if (!InKeptMap(shapes_[i]))
					continue;
				const auto& footprint = FootprintOf(i, a_map, a_mapSerial);
				bool touches = footprint.anywhere;
				for (std::uint8_t f = 0; f < footprint.count && !touches; ++f)
					for (const auto& rect : a_rects)
						touches |= footprint.rects[f].Overlaps(rect);
				if (touches)
					Forward(i);
			}
		}
		/// Up to a_count still shapes the light reaches, from io_cursor on, for the self-check: the walk goes to them too, and their draws go
		/// to the self-check's own map. False: the end was reached.
		bool SelectProbes(std::uint32_t& io_cursor, std::uint32_t a_count)
		{
			for (; io_cursor < shapes_.size() && a_count; ++io_cursor) {
				auto& shape = shapes_[io_cursor];
				if (shape.kind != Kind::kStill || !shape.reached || shape.casts == Casts::kUnknown)
					continue;
				shape.probeFrame = frame_;
				Forward(io_cursor);
				--a_count;
			}
			return io_cursor < shapes_.size();
		}

		// ---- the walk ----------------------------------------------------------------------------------------------------------------

		/// Everything is recorded on the next walk, which has to go on below every object.
		void BeginRecording(std::uint32_t a_frame, double a_now)
		{
			Clear();
			frame_ = a_frame;
			now_ = a_now;
			missed_ = 0;
			disagrees_ = false;
			recording_ = true;
			at_ = kNone;
			free_ = false;
			shape_ = kNone;
		}
		/// The next walk goes on below what is live or selected.
		void BeginWalk()
		{
			recording_ = false;
			at_ = kNone;
			cursor_ = 0;
			free_ = false;
			shape_ = kNone;
		}

		/// Around each object the walk comes to; it goes on below the object if `forward`.
		struct Step
		{
			bool forward = false;
			bool recording = false, free = false;
			std::uint32_t at = kNone, cursor = 0, shape = kNone;  // the surroundings, put back by Leave
			std::uint32_t opened = kNone;                         // the node this step went into
			std::size_t found = 0;                                // recording: where its children start in found_
		};
		Step Enter(Object a_object)
		{
			Step step;
			step.recording = recording_, step.free = free_, step.at = at_, step.cursor = cursor_, step.shape = shape_;
			step.forward = true;
			shape_ = kNone;
			if (free_)  // below something live
				return step;
			if (recording_) {
				RecordObject(a_object, step);
				return step;
			}
			const std::uint32_t ref = at_ == kNone ? (!nodes_.empty() && nodes_[0].object == a_object ? RefNode(0) : 0u) : FindKid(a_object);
			if (at_ != kNone)
				nodes_[at_].entered = true;
			if (IsShape(ref)) {
				auto& shape = shapes_[Index(ref)];
				if (shape.kind == Kind::kLive) {
					if (shape.absorb)
						Absorb(Index(ref));
					else
						free_ = true;
				} else if (shape.forwardFrame == frame_) {
					forwarded_.push_back(Index(ref));
					shape_ = Index(ref);
				} else {
					step.forward = false;
				}
			} else if (IsNode(ref)) {
				auto& node = nodes_[Index(ref)];
				if (node.kind == Kind::kLive) {
					if (node.absorb) {
						node.absorb = false;
						AddLive(node.parent, -1);
						node.kind = Kind::kOpen;
						recording_ = true;
						Open(Index(ref), step);
					} else {
						free_ = true;
					}
				} else if (node.kind == Kind::kOpen && (node.liveBelow || node.forwardFrame == frame_)) {
					node.entered = false;
					step.opened = Index(ref);
					at_ = Index(ref);
					cursor_ = 0;
				} else {
					step.forward = false;
				}
			} else {
				++missed_;  // Verify() did not see it come
				free_ = true;
			}
			return step;
		}
		void Leave(const Step& a_step)
		{
			if (a_step.opened != kNone) {
				if (recording_)
					Close(a_step.opened, a_step.found);
				else if (const auto& node = nodes_[a_step.opened]; node.boundMoved && !node.entered && HasStill(node))
					disagrees_ = true;  // the walk turned back at a node whose children are in the kept map
			}
			recording_ = a_step.recording, free_ = a_step.free, at_ = a_step.at, cursor_ = a_step.cursor, shape_ = a_step.shape;
		}
		/// The walk hands an object to the light.
		void Append(Object a_object)
		{
			if (shape_ != kNone && shapes_[shape_].object == a_object) {
				shapes_[shape_].reached = true;
				shapes_[shape_].appendFrame = frame_;
			}
		}
		/// Objects the walk came to that Verify() should have reported; the walk contradicts the record.
		[[nodiscard]] std::uint32_t Missed() const { return missed_; }
		[[nodiscard]] bool Disagrees() const { return disagrees_; }

		// ---- the draws ---------------------------------------------------------------------------------------------------------------

		/// After the walk. False: every draw of the light is of something live.
		[[nodiscard]] bool PrepareDraws()
		{
			table_.clear();
			if (forwarded_.empty())
				return false;
			std::size_t size = 64;
			while (size < forwarded_.size() * 2)
				size *= 2;
			table_.assign(size, kNone);
			for (const std::uint32_t index : forwarded_) {
				shapes_[index].drawn = false;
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
			return std::any_of(forwarded_.begin(), forwarded_.end(), [this](std::uint32_t a_index) { return shapes_[a_index].probeFrame != frame_; });
		}
		enum class Target : std::uint8_t
		{
			kFrame,  ///< the light's map of this frame
			kKept,   ///< its kept map
			kProbe   ///< the self-check's map
		};
		Target OnDraw(Object a_object)
		{
			if (table_.empty())
				return Target::kFrame;
			for (std::size_t at = Hash(a_object) & (table_.size() - 1); table_[at] != kNone; at = (at + 1) & (table_.size() - 1)) {
				auto& shape = shapes_[table_[at]];
				if (shape.object != a_object)
					continue;
				shape.drawn = true;
				return shape.probeFrame == frame_ ? Target::kProbe : Target::kKept;
			}
			return Target::kFrame;
		}
		/// After the light's last draw of the frame. a_wrong (optional): probes the walk did not reach, or that were drawn against the record.
		void FinishDraws(std::vector<std::uint32_t>* a_wrong = nullptr)
		{
			for (const std::uint32_t index : forwarded_) {
				auto& shape = shapes_[index];
				if (shape.probeFrame != frame_)
					shape.casts = shape.drawn ? Casts::kYes : Casts::kNo;
				else if (a_wrong && (shape.appendFrame != frame_ || shape.drawn != (shape.casts == Casts::kYes)))
					a_wrong->push_back(index);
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
			for (const auto& node : nodes_) {
				counts.nodes += node.kind != Kind::kDead;
				counts.live += node.kind == Kind::kLive;
			}
			for (const auto& shape : shapes_) {
				counts.still += shape.kind == Kind::kStill && shape.reached;
				counts.live += shape.kind == Kind::kLive;
			}
			return counts;
		}
		/// The still shapes (their indices) in the kept map that can touch a rectangle.
		template <class Visit>
		void ForEachIn(const Rect& a_rect, const Map& a_map, std::uint32_t a_mapSerial, const Visit& a_visit)
		{
			for (std::uint32_t i = 0; i < shapes_.size(); ++i) {
				if (!InKeptMap(shapes_[i]))
					continue;
				const auto& footprint = FootprintOf(i, a_map, a_mapSerial);
				bool touches = footprint.anywhere;
				for (std::uint8_t f = 0; f < footprint.count; ++f)
					touches |= footprint.rects[f].Overlaps(a_rect);
				if (touches)
					a_visit(i);
			}
		}

	private:
		static constexpr std::uint32_t kAhead = 12;
		static constexpr std::uint32_t kCheckEvery = 8;  ///< frames between two looks at a live node's contents

		struct Watch
		{
			Object object{};
			std::uint32_t parent = kNone, slot = 0;
		};

		// A kid's entry: 0 none, else index * 2 + 2 (node) or + 3 (shape).
		static std::uint32_t RefNode(std::uint32_t a_index) { return a_index * 2 + 2; }
		static std::uint32_t RefShape(std::uint32_t a_index) { return a_index * 2 + 3; }
		static bool IsNode(std::uint32_t a_ref) { return a_ref && !(a_ref & 1); }
		static bool IsShape(std::uint32_t a_ref) { return a_ref & 1; }
		static std::uint32_t Index(std::uint32_t a_ref) { return (a_ref - 2) >> 1; }
		static std::size_t Hash(Object a_object)
		{
			auto h = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(a_object)) >> 4;
			h *= 0x9E3779B97F4A7C15ull;
			return static_cast<std::size_t>(h >> 32);
		}

		[[nodiscard]] bool InKeptMap(const Shape& a_shape) const { return a_shape.kind == Kind::kStill && a_shape.reached && a_shape.casts != Casts::kNo; }
		[[nodiscard]] bool HasStill(const Node& a_node) const
		{
			for (std::uint32_t k = 0; k < a_node.kidCount; ++k) {
				const std::uint32_t ref = kidRefs_[a_node.kids + k];
				if (IsShape(ref) ? shapes_[Index(ref)].kind == Kind::kStill : IsNode(ref) && nodes_[Index(ref)].kind != Kind::kLive)
					return true;
			}
			return false;
		}

		const Footprint& FootprintOf(std::uint32_t a_index, const Map& a_map, std::uint32_t a_mapSerial)
		{
			auto& shape = shapes_[a_index];
			if (shape.footprintOf != a_mapSerial) {
				shape.footprintOf = a_mapSerial;
				shape.footprint = a_map.Of(Scene::Reach(Scene::BoundOf(shape.state)));
			}
			return shape.footprint;
		}

		void Forward(std::uint32_t a_shape)
		{
			auto& shape = shapes_[a_shape];
			if (shape.forwardFrame == frame_)
				return;
			shape.forwardFrame = frame_;
			ForwardNode(shape.parent);
		}
		void ForwardNode(std::uint32_t a_node)
		{
			for (; a_node != kNone && nodes_[a_node].forwardFrame != frame_; a_node = nodes_[a_node].parent)
				nodes_[a_node].forwardFrame = frame_;
		}
		void AddLive(std::uint32_t a_node, int a_change)
		{
			for (; a_node != kNone; a_node = nodes_[a_node].parent)
				nodes_[a_node].liveBelow += static_cast<std::uint32_t>(a_change);
		}

		void Strike(Settle& io_settle) const
		{
			io_settle.strikes = static_cast<std::uint8_t>(std::min<int>(io_settle.strikes + 1, 32));
			io_settle.Moved(now_, frame_);
		}

		/// A shape's image leaves the kept map.
		void Lose(const Shape& a_shape)
		{
			if (InKeptMap(a_shape))
				dirty_.push_back(Scene::Reach(Scene::BoundOf(a_shape.state)));
		}
		void KillShape(std::uint32_t a_index)
		{
			auto& shape = shapes_[a_index];
			if (shape.kind == Kind::kDead)
				return;
			if (shape.kind == Kind::kLive)
				AddLive(shape.parent, -1);
			Lose(shape);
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
			if (IsShape(a_ref)) {
				KillShape(Index(a_ref));
			} else if (IsNode(a_ref) && nodes_[Index(a_ref)].kind != Kind::kDead) {
				const std::uint32_t index = Index(a_ref);
				KillContents(index);
				if (nodes_[index].kind == Kind::kLive)
					AddLive(nodes_[index].parent, -1);
				nodes_[index].kind = Kind::kDead;
				nodes_[index].state = {};
				freeNodes_.push_back(index);
			}
		}

		/// A new entry in a hole or at the end. Shapes may lie anywhere; a node's index is above its parent's (Verify's order).
		std::uint32_t NewShape(Object a_object, std::uint32_t a_parent)
		{
			std::uint32_t index = static_cast<std::uint32_t>(shapes_.size());
			if (freeShapes_.empty()) {
				shapes_.emplace_back();
			} else {
				index = freeShapes_.back();
				freeShapes_.pop_back();
				shapes_[index] = {};
			}
			shapes_[index].object = a_object;
			shapes_[index].parent = a_parent;
			return index;
		}
		std::uint32_t NewNode(Object a_object, std::uint32_t a_parent)
		{
			std::uint32_t index = static_cast<std::uint32_t>(nodes_.size());
			for (std::size_t tried = 0; tried < std::min<std::size_t>(freeNodes_.size(), 16); ++tried) {
				auto& free = freeNodes_[freeNodes_.size() - 1 - tried];
				if (a_parent != kNone && free <= a_parent)
					continue;
				index = free;
				free = freeNodes_.back();
				freeNodes_.pop_back();
				break;
			}
			if (index == nodes_.size())
				nodes_.emplace_back();
			else
				nodes_[index] = {};
			nodes_[index].object = a_object;
			nodes_[index].parent = a_parent;
			return index;
		}

		std::uint32_t NewLive(Object a_object, std::uint32_t a_parent)
		{
			AddLive(a_parent, 1);
			if (Scene::IsShape(a_object)) {
				const std::uint32_t index = NewShape(a_object, a_parent);
				auto& shape = shapes_[index];
				shape.kind = Kind::kLive;
				shape.settle.Moved(now_, frame_);
				ReadLive(shape);
				return RefShape(index);
			}
			const std::uint32_t index = NewNode(a_object, a_parent);
			auto& node = nodes_[index];
			node.kind = Kind::kLive;
			node.always = Scene::AlwaysLive(a_object);
			node.settle.Moved(now_, frame_);
			return RefNode(index);
		}
		void MakeNodeLive(std::uint32_t a_index)
		{
			KillContents(a_index);
			auto& node = nodes_[a_index];
			node.kind = Kind::kLive;
			node.liveBelow = 0;
			node.always = Scene::AlwaysLive(node.object);
			node.signature = 0;
			Strike(node.settle);
			AddLive(node.parent, 1);
		}

		void CheckNode(std::uint32_t a_index)
		{
			auto* node = &nodes_[a_index];
			if (node->kind == Kind::kDead)
				return;
			if (node->kind == Kind::kLive) {
				node->absorb = false;
				if (node->always || (frame_ + a_index) % kCheckEvery)
					return;
				if (Scene::IsShape(node->object)) {  // another object at the same address
					node->always = true;
					return;
				}
				const std::uint64_t signature = Scene::Signature(node->object);
				if (signature != node->signature) {
					node->signature = signature;
					node->settle.Moved(now_, frame_);
				}
				node->absorb = node->settle.Done(now_, frame_);
				return;
			}
			if (a_index && !Scene::Same(node->object, node->state)) {
				MakeNodeLive(a_index);
				return;
			}
			const Sphere bound = Scene::BoundOf(node->object);
			node->boundMoved = std::memcmp(&bound, &node->bound, sizeof(bound)) != 0;
			if (node->boundMoved) {
				if (node->kind == Kind::kShut) {
					MakeNodeLive(a_index);
					return;
				}
				node->bound = bound;
				ForwardNode(a_index);
			}
			const std::span<const Object> kids = Scene::Kids(node->object);
			if (kids.size() == node->kidCount && (kids.empty() || std::memcmp(kids.data(), kidObjects_.data() + node->kids, kids.size_bytes()) == 0))
				return;
			if (node->kind == Kind::kShut)
				MakeNodeLive(a_index);
			else
				ChangeKids(a_index, kids);
		}

		/// The list of children changed: who left is taken out, who came is live, who only moved in the list stays.
		void ChangeKids(std::uint32_t a_index, std::span<const Object> a_kids)
		{
			const std::uint32_t oldCount = nodes_[a_index].kidCount, count = static_cast<std::uint32_t>(a_kids.size());
			const std::uint32_t kids = KidRange(a_index, count);
			moved_.clear();
			came_.clear();
			for (std::uint32_t k = 0; k < std::max(oldCount, count); ++k) {
				const Object before = k < oldCount ? kidObjects_[kids + k] : Object{}, after = k < count ? a_kids[k] : Object{};
				if (before == after)
					continue;  // its entry, or its watch, stays
				if (before)
					moved_.push_back({ before, kidRefs_[kids + k] });
				if (after)
					came_.push_back({ after, k });
				if (k < count) {
					kidObjects_[kids + k] = after;
					kidRefs_[kids + k] = 0;
				}
			}
			nodes_[a_index].kidCount = count;
			std::sort(moved_.begin(), moved_.end(), [](const Found& a_left, const Found& a_right) { return std::less<Object>{}(a_left.object, a_right.object); });
			for (const auto& came : came_) {
				const auto it = std::lower_bound(moved_.begin(), moved_.end(), came.object, [](const Found& a_left, Object a_right) { return std::less<Object>{}(a_left.object, a_right); });
				if (it != moved_.end() && it->object == came.object && it->ref) {
					kidRefs_[kids + came.ref] = it->ref;
					it->ref = 0;
				} else if (Scene::Hidden(came.object)) {
					watches_.push_back({ came.object, a_index, came.ref });
				} else {
					kidRefs_[kids + came.ref] = NewLive(came.object, a_index);
				}
			}
			for (const auto& gone : moved_)
				Kill(gone.ref);
		}
		/// The node's range in the lists of children, with room for a_count: the old one, or its contents moved to a larger one.
		std::uint32_t KidRange(std::uint32_t a_index, std::uint32_t a_count)
		{
			auto& node = nodes_[a_index];
			if (a_count <= node.kidRoom)
				return node.kids;
			const std::uint32_t kids = static_cast<std::uint32_t>(kidObjects_.size());
			node.kidRoom = a_count + a_count / 4 + 8;
			kidObjects_.resize(kidObjects_.size() + node.kidRoom);
			kidRefs_.resize(kidObjects_.size());
			std::copy_n(kidObjects_.begin() + node.kids, node.kidCount, kidObjects_.begin() + kids);
			std::copy_n(kidRefs_.begin() + node.kids, node.kidCount, kidRefs_.begin() + kids);
			return node.kids = kids;
		}

		/// A hidden child has no entry; it is watched for being shown.
		void CheckWatch(std::uint32_t& io_index)
		{
			const Watch watch = watches_[io_index];
			const auto& parent = nodes_[watch.parent];
			const bool current = (parent.kind == Kind::kOpen || parent.kind == Kind::kShut) && watch.slot < parent.kidCount &&
			                     kidObjects_[parent.kids + watch.slot] == watch.object && !kidRefs_[parent.kids + watch.slot];
			if (current && Scene::Hidden(watch.object))
				return;
			watches_[io_index--] = watches_.back();
			watches_.pop_back();
			if (!current)
				return;
			if (parent.kind == Kind::kShut) {
				MakeNodeLive(watch.parent);
			} else {
				const std::uint32_t ref = NewLive(watch.object, watch.parent);
				kidRefs_[nodes_[watch.parent].kids + watch.slot] = ref;
			}
		}

		void CheckShape(std::uint32_t a_index, std::uint32_t a_mark)
		{
			auto& shape = shapes_[a_index];
			if (shape.kind == Kind::kDead || shape.always)
				return;
			const bool same = Scene::Same(shape.object, shape.state);
			if (shape.kind == Kind::kLive) {
				shape.absorb = same && shape.settle.Done(now_, frame_);
				if (!same) {
					shape.settle.Moved(now_, frame_);
					ReadLive(shape);
				}
				return;
			}
			if (same) {
				if (shape.reached)
					Scene::Mark(shape.object, a_mark);
				return;
			}
			Lose(shape);
			shape.kind = Kind::kLive;
			shape.reached = false;
			shape.absorb = false;
			Strike(shape.settle);
			ReadLive(shape);
			AddLive(shape.parent, 1);
		}
		/// The state a live shape is compared with from now on; none if it is live for good, as is a node that came to the shape's address.
		void ReadLive(Shape& io_shape)
		{
			io_shape.always = !Scene::IsShape(io_shape.object) || Scene::AlwaysLive(io_shape.object);
			if (io_shape.always)
				io_shape.state = {};
			else
				Scene::Read(io_shape.object, io_shape.state);
		}

		/// This frame's draws of a settled shape go to the kept map: from now on it is still.
		void Absorb(std::uint32_t a_index)
		{
			auto& shape = shapes_[a_index];
			shape.absorb = false;
			shape.kind = Kind::kStill;
			shape.reached = false;
			shape.casts = Casts::kUnknown;
			shape.footprintOf = 0;
			shape.forwardFrame = frame_;
			AddLive(shape.parent, -1);
			forwarded_.push_back(a_index);
			shape_ = a_index;
		}

		std::uint32_t FindKid(Object a_object)
		{
			const auto& node = nodes_[at_];
			for (int pass = 0; pass < 2; ++pass) {
				for (; cursor_ < node.kidCount; ++cursor_)
					if (kidObjects_[node.kids + cursor_] == a_object)
						return kidRefs_[node.kids + cursor_++];
				cursor_ = 0;  // not in the list's order: once more from the start
			}
			return 0;
		}

		void RecordObject(Object a_object, Step& io_step)
		{
			std::uint32_t ref;
			if (Scene::AlwaysLive(a_object)) {
				ref = NewLive(a_object, at_);
				free_ = true;
			} else if (Scene::IsShape(a_object)) {
				shape_ = NewShape(a_object, at_);
				auto& shape = shapes_[shape_];
				shape.kind = Kind::kStill;
				shape.settle.strikes = at_ == kNone ? std::uint8_t{ 0 } : nodes_[at_].settle.strikes;
				Scene::Read(a_object, shape.state);
				shape.forwardFrame = frame_;
				forwarded_.push_back(shape_);
				ref = RefShape(shape_);
			} else {
				const std::uint32_t index = NewNode(a_object, at_);
				nodes_[index].kind = Kind::kOpen;
				nodes_[index].settle.strikes = at_ == kNone ? std::uint8_t{ 0 } : nodes_[at_].settle.strikes;
				ref = RefNode(index);
				found_.push_back({ a_object, ref });
				Open(index, io_step);
				return;
			}
			found_.push_back({ a_object, ref });
		}
		/// The walk goes into a node that is being recorded.
		void Open(std::uint32_t a_index, Step& io_step)
		{
			auto& node = nodes_[a_index];
			Scene::Read(node.object, node.state);
			node.bound = Scene::BoundOf(node.object);
			node.boundMoved = false;
			node.liveBelow = 0;
			node.forwardFrame = frame_;
			io_step.opened = a_index;
			io_step.found = found_.size();
			at_ = a_index;
		}
		/// ... and comes back: its list of children, with the entries the walk made.
		void Close(std::uint32_t a_index, std::size_t a_found)
		{
			const std::span<const Object> kids = Scene::Kids(nodes_[a_index].object);
			nodes_[a_index].kidCount = 0;
			const std::uint32_t range = KidRange(a_index, static_cast<std::uint32_t>(kids.size()));
			nodes_[a_index].kidCount = static_cast<std::uint32_t>(kids.size());
			if (found_.size() == a_found && a_index)
				nodes_[a_index].kind = Kind::kShut;
			std::size_t next = a_found;  // the walk went through them in the list's order
			for (std::uint32_t k = 0; k < kids.size(); ++k) {
				kidObjects_[range + k] = kids[k];
				kidRefs_[range + k] = 0;
				if (kids[k] && next < found_.size() && found_[next].object == kids[k])
					kidRefs_[range + k] = found_[next++].ref;
				else if (kids[k] && Scene::Hidden(kids[k]))
					watches_.push_back({ kids[k], a_index, k });
			}
			if (next != found_.size())
				disagrees_ = true;
			found_.resize(a_found);
		}

		struct Found
		{
			Object object{};
			std::uint32_t ref = 0;
		};
		std::vector<Node> nodes_;
		std::vector<Shape> shapes_;
		std::vector<Object> kidObjects_;
		std::vector<std::uint32_t> kidRefs_;
		std::vector<Watch> watches_;
		std::vector<Sphere> dirty_;
		std::vector<std::uint32_t> forwarded_;  // still shapes the walk goes to in this frame
		std::vector<std::uint32_t> table_;      // the same by object, open addressing
		std::vector<Found> found_, moved_, came_;  // came_: ref is the place in the list
		std::vector<std::uint32_t> freeNodes_, freeShapes_;
		std::uint32_t frame_ = 0;
		double now_ = 0.0;
		// the walk
		bool recording_ = false, free_ = false, disagrees_ = false;
		std::uint32_t at_ = kNone, cursor_ = 0, shape_ = kNone, missed_ = 0;
	};

	/**
	 * @brief One light: when its record and its kept map are made and used, and what this frame does with them.
	 *
	 * A light whose view does not change gets a record on a normal frame (kWatching), then, some frames later, its kept map. Everything else is
	 * drawn as the game draws it (kPlain). `Key` is what the map depends on besides the objects; it is compared bytewise.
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
			kPruned   ///< only what is live or selected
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
		static constexpr double kSteadySeconds = 0.5;
		static constexpr std::uint32_t kSteadyFrames = 8, kWatchFrames = 8;
		/// Changed parts are drawn one by one up to this many, and up to this share of the map in all.
		static constexpr std::size_t kMostRects = 24;
		static constexpr double kMostShare = 0.35;

		/// Before the light's scene walk. a_mark: the bit Scene::Mark sets. a_mayPaintAll: this light may draw a whole kept map now.
		Plan& Begin(const Key& a_key, Object a_root, std::uint32_t a_frame, double a_now, std::uint32_t a_mark, bool a_mayPaintAll)
		{
			plan_.walk = Walk::kPlain;
			plan_.kept = plan_.paintAll = false;
			plan_.clear.clear();
			lastFrame = a_frame;
			lastNow = a_now;
			if (std::memcmp(&a_key, &key_, sizeof(Key)) != 0 || a_root != root_) {
				key_ = a_key;
				root_ = a_root;
				Restart(a_now, a_frame);
			}
			if (state_ == State::kPlain) {
				if (a_now - since_ >= kSteadySeconds && a_frame - sinceFrame_ >= kSteadyFrames) {
					record.BeginRecording(a_frame, a_now);
					plan_.walk = Walk::kRecord;
					state_ = State::kWatching;
					sinceFrame_ = a_frame;
				}
				return plan_;
			}
			if (!record.Verify(a_root, a_frame, a_now, a_mark) || record.TooLarge()) {
				Restart(a_now, a_frame);
				return plan_;
			}
			if (state_ == State::kWatching) {
				if (a_frame - sinceFrame_ < kWatchFrames || !a_mayPaintAll)
					return plan_;
				PaintAll();
			} else {
				FindChangedParts();
			}
			plan_.kept = true;
			plan_.walk = Walk::kPruned;
			record.BeginWalk();
			return plan_;
		}
		/// After the walk. False: the walk contradicted the record; nothing of this frame's plan holds, the light has to be walked and drawn the
		/// plain way.
		bool EndWalk()
		{
			if (plan_.walk == Walk::kPlain || (!record.Empty() && !record.Disagrees()))
				return true;
			const bool pruned = plan_.walk == Walk::kPruned;
			Restart(lastNow, lastFrame);
			return !pruned;
		}
		/// The views the light was drawn with this frame.
		void SetMap(const Map& a_map)
		{
			if (std::memcmp(&a_map, &map_, sizeof(Map)) != 0) {
				map_ = a_map;
				++mapSerial_;
			}
		}
		/// Forgets the record; a plan made in this frame does not hold any more either.
		void Restart(double a_now, std::uint32_t a_frame)
		{
			record.Clear();
			plan_.walk = Walk::kPlain;
			plan_.kept = plan_.paintAll = false;
			plan_.clear.clear();
			state_ = State::kPlain;
			since_ = a_now;
			sinceFrame_ = a_frame;
		}

		[[nodiscard]] State Now() const { return state_; }
		[[nodiscard]] const Plan& ThisFrame() const { return plan_; }
		[[nodiscard]] const Map& Views() const { return map_; }
		[[nodiscard]] std::uint32_t ViewsSerial() const { return mapSerial_; }

		Rec record;
		std::uint32_t lastFrame = 0;  ///< the last frame the light was walked in
		double lastNow = 0.0;

	private:
		void PaintAll()
		{
			record.SelectAll();
			plan_.paintAll = true;
			plan_.clear.clear();
			state_ = State::kKept;
		}
		void FindChangedParts()
		{
			if (record.Dirty().empty())
				return;
			std::int64_t area = 0;
			for (const auto& sphere : record.Dirty()) {
				const Footprint footprint = map_.Of(sphere);
				if (footprint.anywhere)
					return PaintAll();
				for (std::uint8_t i = 0; i < footprint.count; ++i) {
					area += footprint.rects[i].Area();
					plan_.clear.push_back(footprint.rects[i]);
				}
				if (plan_.clear.size() > kMostRects || static_cast<double>(area) > kMostShare * map_.width * map_.height)
					return PaintAll();
			}
			if (!plan_.clear.empty())
				record.SelectOverlapping(plan_.clear, map_, mapSerial_);
		}

		State state_ = State::kPlain;
		Plan plan_;
		Key key_{};
		Object root_{};
		Map map_{};
		std::uint32_t mapSerial_ = 1;
		double since_ = 0.0;
		std::uint32_t sinceFrame_ = 0;
	};
}
