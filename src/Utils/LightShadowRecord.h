#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <utility>
#include <vector>

/**
 * @brief What a light's shadow map holds, remembered: the part of LightShadowCache that knows no engine.
 *
 * Record is the tree of scene objects one light's scene walk went through, with everything that decides how an object looks in the light's map.
 * Every frame Verify() compares it with the scene. An object is either still (its image is in the light's kept map) or live (drawn every
 * frame). What changes becomes live in the frame it changes, and the area it covered in the kept map is reported to be drawn again; what
 * stayed the same for half a second is taken back. The scene walk itself stays the engine's: Enter() only answers whether it goes on below
 * an object, and is told what it finds. FinishDraws() compares what was drawn with what was recorded.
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

	/// Scene::Unkept's answers: 0 may be still, 1 a node that hands over what is not among its children; the others are the scene's own.
	inline constexpr std::uint8_t kMayBeStill = 0, kOwnWalk = 1;
	inline constexpr std::size_t kUnkeptCodes = 32;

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
			std::uint8_t always = 0; ///< live for good, and why (Scene::Unkept)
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
			std::uint8_t always = 0;
			std::uint8_t missed = 0;  ///< frames in a row the walk did not hand it over
			bool absorb = false;
			bool reached = false;  ///< the walk hands it to the light (engine: BSShaderAccumulator gets it)
			bool drawn = false;    ///< a draw of it came while it was being drawn into a kept map
			bool whole = false;    ///< nothing of it was in the kept map when that began
			bool redo = false;     ///< its part of the kept map is not to be relied on: cleared and drawn again next frame
			std::uint32_t footprintOf = 0;
			Settle settle;
			Footprint footprint;
			typename Scene::ShapeState state;
		};

		struct Counts
		{
			std::uint32_t nodes = 0, still = 0;
			std::uint32_t moving = 0;                               ///< live now: it may become still
			std::array<std::uint32_t, kUnkeptCodes> unkept{};       ///< live for good, by reason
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
			dirty_.swap(pending_);
			forwarded_.clear();
			if (nodes_.empty() || nodes_[0].object != a_root || nodes_[0].kind != Kind::kOpen || !scene.Same(a_root, nodes_[0].state))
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
		/// The bounds of what the kept map still shows but the scene does not any more, and of what has to be drawn again.
		[[nodiscard]] const std::vector<Sphere>& Dirty() const { return dirty_; }

		/// Still shapes that have to be drawn into the kept map in this frame: all, or those that touch a rectangle.
		void SelectAll()
		{
			for (std::uint32_t i = 0; i < shapes_.size(); ++i)
				if (InKeptMap(shapes_[i]))
					Forward(i, true);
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
					Forward(i, shapes_[i].redo || shapes_[i].casts == Casts::kUnknown);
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
				Forward(io_cursor, false);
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
			std::size_t found = 0, forwarded = 0;                 // recording: where its children start in found_, its shapes in forwarded_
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
					Close(a_step);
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
			std::vector<std::uint32_t> wrong;  ///< probes that were not drawn as recorded though nothing about them changed
			bool changed = false;              ///< a probe changed after it was compared: the self-check's round means nothing
		};
		/// After the light's last draw of the frame. Other threads of the game write to the scene while a light is compared, walked and drawn (the
		/// main view's walk: fades, levels of detail, a switch node's child). What was not drawn as recorded, or changed since it was compared,
		/// is cleared and drawn again next frame.
		void FinishDraws(Finish& o_finish)
		{
			for (const std::uint32_t index : forwarded_) {
				auto& shape = shapes_[index];
				const bool handed = shape.appendFrame == frame_, changed = !scene.Same(shape.object, shape.state);
				if (shape.probeFrame == frame_) {
					if (changed || !PathSame(shape.parent))
						o_finish.changed = true;
					else if (!handed || shape.drawn != (shape.casts == Casts::kYes))
						o_finish.wrong.push_back(index);
					continue;
				}
				shape.redo = false;
				if (handed)
					shape.missed = 0;
				if (changed) {
					// It was drawn as it was, as it is, or not at all.
					shape.casts = Casts::kUnknown;
					pending_.push_back(Scene::Reach(Scene::BoundOf(shape.object)));
					Redo(shape);
				} else if (shape.drawn) {
					shape.casts = Casts::kYes;
				} else if (!shape.whole) {
					Redo(shape);  // part of its image was cleared, the rest is still there
				} else if (handed) {
					shape.casts = Casts::kNo;
				} else if (++shape.missed < 3) {
					shape.casts = Casts::kUnknown;
					Redo(shape);
				} else {
					shape.reached = false;  // the light does not get it, and nothing of it is left in the kept map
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
			const auto live = [&counts](std::uint8_t a_always) { ++(a_always ? counts.unkept[std::min<std::size_t>(a_always, kUnkeptCodes - 1)] : counts.moving); };
			for (const auto& node : nodes_) {
				counts.nodes += node.kind != Kind::kDead;
				if (node.kind == Kind::kLive)
					live(node.always);
			}
			for (const auto& shape : shapes_) {
				counts.still += shape.kind == Kind::kStill && shape.reached;
				if (shape.kind == Kind::kLive)
					live(shape.always);
			}
			return counts;
		}
		/// Still shapes with an image in the kept map.
		[[nodiscard]] std::uint32_t Casting() const
		{
			return static_cast<std::uint32_t>(std::count_if(shapes_.begin(), shapes_.end(), [this](const Shape& a_shape) { return InKeptMap(a_shape) && a_shape.casts == Casts::kYes; }));
		}
		/// How this light's walk reads the scene (Scene's own settings).
		Scene scene;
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
		static constexpr std::uint32_t kCheckEvery = 4;  ///< frames between two looks at a live node's contents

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

		/// The walk goes to a still shape in this frame. a_whole: its whole footprint in the kept map is empty.
		void Forward(std::uint32_t a_shape, bool a_whole)
		{
			auto& shape = shapes_[a_shape];
			if (shape.forwardFrame == frame_)
				return;
			shape.forwardFrame = frame_;
			shape.whole = a_whole;
			forwarded_.push_back(a_shape);
			ForwardNode(shape.parent);
		}
		void Redo(Shape& io_shape)
		{
			io_shape.redo = true;
			pending_.push_back(Scene::Reach(Scene::BoundOf(io_shape.state)));
		}
		/// No node above an entry changed since it was compared.
		bool PathSame(std::uint32_t a_node) const
		{
			for (; a_node != kNone; a_node = nodes_[a_node].parent) {
				const auto& node = nodes_[a_node];
				const Sphere bound = Scene::BoundOf(node.object);
				if (node.kind != Kind::kOpen || !scene.Same(node.object, node.state) || std::memcmp(&bound, &node.bound, sizeof(bound)) != 0)
					return false;
			}
			return true;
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
			node.always = scene.Unkept(a_object);
			node.settle.Moved(now_, frame_);
			return RefNode(index);
		}
		void MakeNodeLive(std::uint32_t a_index)
		{
			KillContents(a_index);
			auto& node = nodes_[a_index];
			node.kind = Kind::kLive;
			node.liveBelow = 0;
			node.always = scene.Unkept(node.object);
			node.signature = 0;
			node.settle.Moved(now_, frame_);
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
					node->always = kOwnWalk;
					return;
				}
				const std::uint64_t signature = scene.Signature(node->object);
				if (signature != node->signature) {
					node->signature = signature;
					node->settle.Moved(now_, frame_);
				}
				node->absorb = node->settle.Done(now_, frame_);
				return;
			}
			if (a_index && !scene.Same(node->object, node->state)) {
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
			const bool same = scene.Same(shape.object, shape.state);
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
			shape.settle.Moved(now_, frame_);
			ReadLive(shape);
			AddLive(shape.parent, 1);
		}
		/// The state a live shape is compared with from now on; none if it is live for good, as is a node that came to the shape's address.
		void ReadLive(Shape& io_shape)
		{
			io_shape.always = Scene::IsShape(io_shape.object) ? scene.Unkept(io_shape.object) : kOwnWalk;
			if (io_shape.always)
				io_shape.state = {};
			else
				scene.Read(io_shape.object, io_shape.state);
		}

		/// This frame's draws of a settled shape go to the kept map: from now on it is still.
		void Absorb(std::uint32_t a_index)
		{
			auto& shape = shapes_[a_index];
			shape.absorb = false;
			shape.kind = Kind::kStill;
			shape.reached = false;
			shape.casts = Casts::kUnknown;
			shape.missed = 0;
			shape.whole = true;
			shape.redo = false;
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
			const std::uint8_t unkept = scene.Unkept(a_object);
			if (unkept && at_ == kNone)
				disagrees_ = true;  // nothing can be kept of a scene like that
			if (unkept && at_ != kNone) {
				ref = NewLive(a_object, at_);
				free_ = true;
			} else if (Scene::IsShape(a_object)) {
				shape_ = NewShape(a_object, at_);
				auto& shape = shapes_[shape_];
				shape.kind = Kind::kStill;
				shape.whole = true;
				scene.Read(a_object, shape.state);
				shape.forwardFrame = frame_;
				forwarded_.push_back(shape_);
				ref = RefShape(shape_);
			} else {
				const std::uint32_t index = NewNode(a_object, at_);
				nodes_[index].kind = Kind::kOpen;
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
			scene.Read(node.object, node.state);
			node.bound = Scene::BoundOf(node.object);
			node.boundMoved = false;
			node.liveBelow = 0;
			node.forwardFrame = frame_;
			io_step.opened = a_index;
			io_step.found = found_.size();
			io_step.forwarded = forwarded_.size();
			at_ = a_index;
		}
		/// ... and comes back: its list of children, with the entries the walk made, in whatever order it came to them. If it came to something
		/// that is not a child, or the node changed meanwhile, the node stays live instead.
		void Close(const Step& a_step)
		{
			const std::uint32_t index = a_step.opened;
			const std::span<const Object> kids = Scene::Kids(nodes_[index].object);
			nodes_[index].kidCount = 0;
			const std::uint32_t range = KidRange(index, static_cast<std::uint32_t>(kids.size()));
			nodes_[index].kidCount = static_cast<std::uint32_t>(kids.size());
			const std::size_t count = found_.size() - a_step.found;
			if (!count && index)
				nodes_[index].kind = Kind::kShut;
			std::size_t next = 0, taken = 0;
			for (std::uint32_t k = 0; k < kids.size(); ++k) {
				kidObjects_[range + k] = kids[k];
				kidRefs_[range + k] = 0;
				if (!kids[k])
					continue;
				for (std::size_t tried = 0; tried < count && !kidRefs_[range + k]; ++tried) {
					auto& found = found_[a_step.found + (next + tried) % count];
					if (found.object != kids[k] || !found.ref)
						continue;
					kidRefs_[range + k] = std::exchange(found.ref, 0);
					next = (next + tried + 1) % count;
					++taken;
				}
				if (!kidRefs_[range + k] && Scene::Hidden(kids[k]))
					watches_.push_back({ kids[k], index, k });
			}
			const bool changed = !scene.Same(nodes_[index].object, nodes_[index].state);
			if (taken != count || changed) {
				if (index) {
					// What was recorded below it is drawn into the light's map of this frame, not into the kept one.
					for (std::size_t i = a_step.found; i < found_.size(); ++i)
						Kill(found_[i].ref);
					forwarded_.resize(a_step.forwarded);
					MakeNodeLive(index);
					if (taken != count)
						nodes_[index].always = kOwnWalk;
				} else {
					disagrees_ = true;
				}
			}
			found_.resize(a_step.found);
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
		std::vector<Sphere> dirty_, pending_;  // pending_: for the next frame
		std::vector<std::uint32_t> forwarded_;  // still shapes the walk goes to in this frame
		std::vector<std::uint32_t> table_;      // the same by object, open addressing
		std::vector<Found> found_, moved_, came_;  // came_: ref is the place in the list
		std::vector<std::uint32_t> freeNodes_, freeShapes_;
		std::uint32_t frame_ = 0;
		double now_ = 0.0;
		// the walk
		bool recording_ = false, free_ = false, disagrees_ = false;
		std::uint32_t at_ = kNone, cursor_ = 0, shape_ = kNone, missed_ = 0, draw_ = kNone;
	};

	/// Why a light is drawn the game's way in a frame.
	enum class Reason : std::uint8_t
	{
		// the caller's
		kOff,
		kNotInstalled,
		kObjectList,    ///< the engine gave it a list of objects of its own
		kOtherScene,    ///< a menu's 3D
		kUnreadable,    ///< no camera, no scene, an unexpected layout
		kFailedCheck,   ///< the self-check found a difference: until the scene changes
		kNoMemory,
		// what ended its record, for as long as there is none: until its view has been the same for kSteadySeconds after that
		kNewLight,      ///< it has just come (or come back)
		kViewChanges,   ///< its position, direction or radius changed (always for a carried torch)
		kRoomsChange,   ///< what it sees through the doors changed, nothing else
		kSceneChanges,  ///< the scene's root is another one, or changed
		kTooLarge,      ///< it reaches more objects than are kept (kLargeSeconds)
		kContradicted,  ///< the walk did not agree with the record
		kNotDrawn,      ///< the game walked it and did not draw it
		kMissedWrites,  ///< it was not walked while meshes or textures were rewritten
		kNothingCasts,  ///< nothing came to be drawn into its kept map (kLargeSeconds)
		// on the way
		kWaitsTurn,     ///< one light at a time is recorded or given its kept map
		kWatching,      ///< recorded a moment ago
		kCount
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
		static constexpr double kSteadySeconds = 0.5, kLargeSeconds = 30.0;
		static constexpr std::uint32_t kSteadyFrames = 8, kWatchFrames = 8;
		/// Changed parts are drawn one by one up to this many, and up to this share of the map in all.
		static constexpr std::size_t kMostRects = 24;
		static constexpr double kMostShare = 0.35;

		/// Before the light's scene walk. a_mark: the bit Scene::Mark sets. a_mayBegin: this light may be recorded or draw its first whole kept
		/// map now; a light that needs it waits.
		Plan& Begin(const Key& a_key, Object a_root, std::uint32_t a_frame, double a_now, std::uint32_t a_mark, bool a_mayBegin)
		{
			plan_.walk = Walk::kPlain;
			plan_.kept = plan_.paintAll = false;
			plan_.clear.clear();
			lastFrame = a_frame;
			lastNow = a_now;
			waits_ = first_ = false;
			if (const bool other = a_root != root_; other || std::memcmp(&a_key, &key_, sizeof(Key)) != 0) {
				const bool first = !keyed_;
				Reason why = Reason::kSceneChanges;
				if (!other) {
					Key rooms = key_;
					rooms.rooms = a_key.rooms;
					why = std::memcmp(&a_key, &rooms, sizeof(Key)) == 0 ? Reason::kRoomsChange : Reason::kViewChanges;
				}
				key_ = a_key;
				root_ = a_root;
				keyed_ = true;
				Restart(a_now, a_frame, first ? Reason::kNewLight : why);
			}
			if (state_ == State::kPlain) {
				if (a_now - since_ < (why_ == Reason::kTooLarge || why_ == Reason::kNothingCasts ? kLargeSeconds : kSteadySeconds) || a_frame - sinceFrame_ < kSteadyFrames)
					return plan_;
				waits_ = !a_mayBegin;
				if (a_mayBegin) {
					record.BeginRecording(a_frame, a_now);
					plan_.walk = Walk::kRecord;
					state_ = State::kWatching;
					sinceFrame_ = a_frame;
				}
				return plan_;
			}
			if (!record.Verify(a_root, a_frame, a_now, a_mark)) {
				Restart(a_now, a_frame, Reason::kSceneChanges);
				return plan_;
			}
			if (record.TooLarge()) {
				Restart(a_now, a_frame, Reason::kTooLarge);
				return plan_;
			}
			if (state_ == State::kWatching) {
				if (a_frame - sinceFrame_ < kWatchFrames)
					return plan_;
				waits_ = !a_mayBegin;
				if (waits_)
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
			Restart(lastNow, lastFrame, Reason::kContradicted);
			return !pruned;
		}
		/// This light begins something in this frame that one light at a time does.
		[[nodiscard]] bool Begins() const { return plan_.walk == Walk::kRecord || first_; }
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
			first_ = state_ == State::kWatching;
			record.SelectAll();
			plan_.paintAll = true;
			plan_.clear.clear();
			state_ = State::kKept;
		}
		void FindChangedParts()
		{
			for (const auto& sphere : record.Dirty()) {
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
		Object root_{};
		Map map_{};
		std::uint32_t mapSerial_ = 1;
		double since_ = 0.0;
		std::uint32_t sinceFrame_ = 0;
	};
}
