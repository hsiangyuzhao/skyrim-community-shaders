#pragma once

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>

/**
 * @brief The one rule deciding which shadow casters are left out of a shadow map. No engine types: tools/shadow_caster_cull_test.cpp
 * compiles this file. Batch39Engine.cpp (CullCaster) feeds it from the pass being drawn; the bracket around a shadow map picks the rule:
 *
 *  - kSmallFar (far sun cascades): the caster's bound radius is below slope x its distance to the eye.
 *  - kShadowVolume (spot, hemisphere and omni lights): the light's shadow mask has the same value at every pixel with and without the caster.
 *
 * The mask is what counts, not the light: blended surfaces read it at the pixel BEHIND them, which may be the sky or a wall far beyond the light's
 * radius. The engine draws it as a full-screen pass per light (Utility.hlsl RENDER_SHADOWMASKSPOT / PB / DPB) that rebuilds a position P from the
 * depth of every pixel, sky included. So every P in the view counts, however far from the light: there is no far plane and no light radius here.
 *
 * With the light at A, a caster inside the ball (C, R) changes the map only in directions that meet the ball, and the mask at P only when the
 * segment A-P meets it at some Q. P lies in the ball scaled about A by k = |AP| / |AQ| >= 1. A plane is linear in k, so the whole set is outside a
 * view plane when the ball itself (k = 1) and the direction it is stretched in (k without end) are, and outside a plane through A that has the
 * whole view on its other side when the ball is. What the mask adds (Utility.hlsl), each covered by a larger ball or plane offset:
 *  - it reads the map up to filterAngle away from P's own direction: R grows by filterAngle x (d + R), d = |C - A|;
 *  - it moves P itself by up to filterOffset: every plane moves out by it;
 *  - paraboloid maps draw straight lines between projected vertices. The projection is stereographic, so a cone that does not contain the
 *    far pole maps to a disc and the drawn triangle stays inside the cone, but its depth is interpolated: a receiver on the cone's rim may be
 *    shadowed from d - R on, at most sqrt(2) R from C. Casters whose cone contains a pole that is the far one of a drawn map are kept;
 *  - an omni light's two maps share one texture, edge to edge, and meet where both look along the light's up axis: up in one half, DOWN in the
 *    other. A lookup next to that seam reads the other half, so a caster can darken receivers on the opposite side of the light. Only casters
 *    that touch the plane between the halves are drawn there, and those are kept. How near counts: the comparison reads up to half a texel past
 *    the seam, 2 / size radians (0.5 units at 1000 units and 4096 texels); r already holds filterAngle x d, 24 times that. A receiver up to 1
 *    unit behind its half's plane also reads past it (without the filter disc), by 1 / |AP| radians: at most 1 / (d - R) for a caster in front
 *    of it, and as the ball must stay clear of the light (d > sqrt(2) R) that is below 3.5 / d, which kSeamLeak units at distance d cover.
 *    A hemisphere light has a texture slice of its own and the engine clamps lookups at its edges: no seam;
 *  - a spot light's mask has no test for receivers behind the light. They read the map mirrored through A: the mirrored set (k <= 0) has to be
 *    outside the view as well.
 * The one place where the map does not matter: a spot light's mask is visibility x (1 - (distance from the map's centre)^falloff). With falloff > 0
 * that is 0 or less from the circle on that touches the map's sides. The target is unsigned and the engine clears a light's channel to 0 (only
 * the sun's channel is cleared to 1), so whether such a pixel is written or discarded by the alpha test, it holds 0. Hence a caster wholly
 * outside the cone changes nothing, and mirrored receivers count only inside the mirrored cone.
 */
namespace ShadowCasterCull
{
// The plugin is built with /fp:fast; the comparisons below rely on NaN and on the written order of operations.
#pragma float_control(precise, on, push)

	struct Vec3
	{
		float x = 0.0f, y = 0.0f, z = 0.0f;
	};
	[[nodiscard]] inline Vec3 operator+(const Vec3& a, const Vec3& b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
	[[nodiscard]] inline Vec3 operator-(const Vec3& a, const Vec3& b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
	[[nodiscard]] inline Vec3 operator*(const Vec3& a, float s) { return { a.x * s, a.y * s, a.z * s }; }
	[[nodiscard]] inline float Dot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

	[[nodiscard]] inline bool Finite(float a) { return (std::bit_cast<std::uint32_t>(a) & 0x7F800000u) != 0x7F800000u; }
	[[nodiscard]] inline bool Finite(const Vec3& a) { return Finite(a.x) && Finite(a.y) && Finite(a.z); }

	/// A perspective camera: unit axes, and the view edges as tangents (left and bottom negative for a centred view).
	struct Camera
	{
		Vec3 eye, forward, up, right;
		float tanLeft = 0.0f, tanRight = 0.0f, tanTop = 0.0f, tanBottom = 0.0f;
	};

	struct Light
	{
		bool usable = false;
		Vec3 position;              ///< the shadow camera's position: the point the map is projected from
		Vec3 axis;                  ///< its unit forward axis
		float filterAngle = 0.0f;   ///< radians the mask's filter can look away from a receiver's own direction
		float filterOffset = 0.0f;  ///< units the mask's filter moves the receiver
		float coneTangent = 0.0f;   ///< spot: tangent of the half-angle from which on its mask is 0
		bool paraboloid = false;    ///< hemisphere / omni light (else a spot light)
		bool bothHalves = false;    ///< omni: a paraboloid map for each side of the axis
	};

	inline constexpr float kFilterReach = 2.0f;   ///< texels beyond the filter's own disc: the comparison's four texels, the rasteriser's texel centres
	inline constexpr float kSeamLeak = 4.0f;      ///< units: what lies this near the plane between an omni light's halves can show in the other one
	inline constexpr float kSeamOffset = 6.0f;    ///< units: receivers up to 1 unit behind a paraboloid map's plane read it past its edge

	/// A spot light from its shadow camera: the view edges as tangents, the mask's falloff exponent, the shadow map's size in texels and
	/// fPoissonRadiusScale (the radius of the mask's filter disc in texels).
	[[nodiscard]] inline Light SpotLight(const Vec3& a_position, const Vec3& a_axis, float a_left, float a_right, float a_top, float a_bottom, float a_falloff,
		float a_mapSize, float a_poisson)
	{
		Light l;
		l.position = a_position;
		l.axis = a_axis;
		l.coneTangent = std::max({ std::abs(a_left), std::abs(a_right), std::abs(a_top), std::abs(a_bottom) });
		// A texel is a step in tangents, which is never less than the angle.
		l.filterAngle = (a_poisson + kFilterReach) * 2.0f * l.coneTangent / a_mapSize;
		l.usable = Finite(a_falloff) && a_falloff > 0.0f && Finite(a_left) && Finite(a_right) && Finite(a_top) && Finite(a_bottom) &&
		           a_mapSize >= 64.0f && a_poisson >= 0.0f;
		return l;
	}

	/// A hemisphere or (a_bothHalves) omni light. Each paraboloid map is 2 units across and turns by at most 2 radians per unit; an omni light keeps
	/// its two in the upper and lower half of one map. Its filter moves the receiver inside a box of fPoissonRadiusScale x 2048 / size units.
	[[nodiscard]] inline Light ParaboloidLight(const Vec3& a_position, const Vec3& a_axis, bool a_bothHalves, float a_mapSize, float a_poisson)
	{
		Light l;
		l.position = a_position;
		l.axis = a_axis;
		l.paraboloid = true;
		l.bothHalves = a_bothHalves;
		l.filterAngle = (a_poisson + kFilterReach) * (a_bothHalves ? 8.0f : 4.0f) / a_mapSize;
		l.filterOffset = 1.7321f * a_poisson * 2048.0f / a_mapSize + kSeamOffset;
		l.usable = a_mapSize >= 64.0f && a_poisson >= 0.0f;
		return l;
	}

	// Safety margins on top of the exact set above: camera jitter, first-person near range, bounds slightly off their vertices.
	inline constexpr float kTanScale = 1.05f, kTanAdd = 0.02f;       ///< the view's half-angles, as tangents
	inline constexpr float kPlaneOffset = 16.0f;                     ///< units every view plane moves out
	inline constexpr float kRadiusScale = 1.02f, kRadiusAdd = 2.0f;  ///< the caster's bound
	inline constexpr float kEdgeSlack = 0.0002f;                     ///< radians: rounding of the planes through the light

	enum class Rule : std::uint8_t
	{
		kOff,
		kSmallFar,
		kShadowVolume
	};

	/// Everything one shadow map's casters are tested against.
	struct Context
	{
		static constexpr int kPlanes = 5;  ///< left, right, top, bottom, behind the eye (no far plane)
		Rule rule = Rule::kOff;
		bool paraboloid = false, bothHalves = false;
		bool mirrored = false;       ///< spot: the view reaches into the light's cone mirrored through the light
		float slope = 0.0f;          ///< kSmallFar
		Vec3 eye;                    ///< kSmallFar
		Vec3 light, axis;            ///< kShadowVolume
		float filterAngle = 0.0f;
		float coneSin = 0.0f, coneCos = 0.0f;  ///< spot: the half-angle beyond which its mask is 0
		Vec3 normal[kPlanes];        ///< unit, towards the inside of the view
		float lightSide[kPlanes]{};  ///< the light's signed distance to each plane (negative: outside)
		static constexpr int kMaxEdges = 8;
		Vec3 edge[kMaxEdges];  ///< unit normals of the planes through the light that touch the view, towards it (none with the light in the view)
		int edges = 0;
	};

	[[nodiscard]] inline Context SmallFar(const Vec3& a_eye, float a_slope)
	{
		Context c;
		c.rule = Rule::kSmallFar;
		c.eye = a_eye;
		c.slope = a_slope;
		return c;
	}

	/// The planes through the light that touch the view on one side: the view, seen from the light, lies inside them all.
	/// a_tan: the widened view edges (left, right, bottom, top); a_offset: what every view plane moves out by.
	inline void FindEdges(Context& a_context, const Vec3& a_fromEye, const Camera& a_camera, const float (&a_tan)[4], float a_offset)
	{
		// The view is spanned by its four corners on the plane behind the eye (each side moved out by the offset measured along its plane's normal)
		// and the four directions of its corner rays, which have no end.
		Vec3 corner[8];
		for (int i = 0; i < 8; ++i) {
			const float tx = a_tan[i & 1], ty = a_tan[2 + ((i >> 1) & 1)];
			if (i < 4) {
				const float x = -tx * a_offset + (i & 1 ? 1.0f : -1.0f) * a_offset * std::sqrt(1.0f + tx * tx);
				const float y = -ty * a_offset + (i & 2 ? 1.0f : -1.0f) * a_offset * std::sqrt(1.0f + ty * ty);
				corner[i] = a_camera.right * x + a_camera.up * y - a_camera.forward * a_offset - a_fromEye;
				if (!(Dot(corner[i], corner[i]) > 1.0f))
					return;
			} else {
				corner[i] = a_camera.forward + a_camera.right * tx + a_camera.up * ty;
			}
			corner[i] = corner[i] * (1.0f / std::sqrt(Dot(corner[i], corner[i])));
		}
		for (int i = 0; i < 8; ++i)
			for (int j = i + 1; j < 8; ++j) {
				const Vec3 &a = corner[i], &b = corner[j];
				Vec3 n{ a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x };
				const float length = std::sqrt(Dot(n, n));
				if (!(length > 0.001f))
					continue;
				n = n * (1.0f / length);
				float low = 0.0f, high = 0.0f;
				for (const Vec3& c : corner) {
					low = std::min(low, Dot(n, c));
					high = std::max(high, Dot(n, c));
				}
				// Within kEdgeSlack of all corners on one side, and not all of them on the plane.
				const bool above = low > -0.5f * kEdgeSlack && high > kEdgeSlack, below = high < 0.5f * kEdgeSlack && low < -kEdgeSlack;
				if ((above || below) && a_context.edges < Context::kMaxEdges)
					a_context.edge[a_context.edges++] = above ? n : n * -1.0f;
			}
	}

	/// kOff (nothing is culled) when any input is unusable.
	[[nodiscard]] inline Context ShadowVolume(const Camera& a_camera, const Light& a_light)
	{
		const Camera& v = a_camera;
		const Light& l = a_light;
		const auto unit = [](const Vec3& a) { return std::abs(Dot(a, a) - 1.0f) < 0.01f; };
		if (!Finite(v.eye) || !Finite(v.forward) || !Finite(v.up) || !Finite(v.right) || !Finite(v.tanLeft) || !Finite(v.tanRight) ||
			!Finite(v.tanTop) || !Finite(v.tanBottom) || !l.usable || !Finite(l.position) || !Finite(l.axis) || !Finite(l.filterAngle) ||
			!Finite(l.filterOffset))
			return {};
		if (!unit(v.forward) || !unit(v.up) || !unit(v.right) || !unit(l.axis) || !(v.tanRight > v.tanLeft) || !(v.tanTop > v.tanBottom) ||
			!(l.filterAngle >= 0.0f && l.filterAngle < 0.5f) || !(l.filterOffset >= 0.0f) ||
			(!l.paraboloid && !(Finite(l.coneTangent) && l.coneTangent > 0.0f)))
			return {};

		Context c;
		c.rule = Rule::kShadowVolume;
		c.paraboloid = l.paraboloid;
		c.bothHalves = l.bothHalves;
		c.light = l.position;
		c.axis = l.axis;
		c.filterAngle = l.filterAngle;
		const auto widen = [](float a_tan, float a_sign) { return a_tan + a_sign * (std::abs(a_tan) * (kTanScale - 1.0f) + kTanAdd); };
		const float left = widen(v.tanLeft, -1.0f), right = widen(v.tanRight, 1.0f), top = widen(v.tanTop, 1.0f), bottom = widen(v.tanBottom, -1.0f);
		const auto normalised = [](const Vec3& a) { return a * (1.0f / std::sqrt(Dot(a, a))); };
		c.normal[0] = normalised(v.right - v.forward * left);
		c.normal[1] = normalised(v.forward * right - v.right);
		c.normal[2] = normalised(v.forward * top - v.up);
		c.normal[3] = normalised(v.up - v.forward * bottom);
		c.normal[4] = v.forward;
		const Vec3 fromEye = l.position - v.eye;
		for (int i = 0; i < Context::kPlanes; ++i)
			c.lightSide[i] = Dot(c.normal[i], fromEye) + kPlaneOffset + l.filterOffset;
		FindEdges(c, fromEye, v, { left, right, bottom, top }, kPlaneOffset + l.filterOffset);

		if (!l.paraboloid) {
			// In front of the light's plane everywhere: the eye and the view's four corner rays.
			c.mirrored = !(-Dot(l.axis, fromEye) > kPlaneOffset + l.filterOffset);
			for (const float x : { left, right })
				for (const float y : { bottom, top })
					c.mirrored = c.mirrored || !(Dot(l.axis, v.forward + v.right * x + v.up * y) >= 0.0f);
			// Or the mirrored cone on the far side of one view plane: the light is, and no direction of the cone turns towards the plane.
			const float half = std::atan(l.coneTangent * 1.02f);
			c.coneSin = std::sin(half);
			c.coneCos = std::cos(half);
			for (int i = 0; i < Context::kPlanes; ++i) {
				const float angle = std::acos(std::clamp(-Dot(c.normal[i], l.axis), -1.0f, 1.0f));
				c.mirrored = c.mirrored && !(c.lightSide[i] < 0.0f && angle - half > 1.572f);
			}
		}
		return c;
	}

	/// kShadowVolume: nothing inside the ball changes the light's mask anywhere in the view.
	[[nodiscard]] inline bool ShadowMissesView(const Context& a_context, const Vec3& a_center, float a_radius)
	{
		const Context& c = a_context;
		if (!(a_radius > 0.0f) || !Finite(a_radius) || !Finite(a_center))
			return false;
		const Vec3 v = a_center - c.light;
		const float dd = Dot(v, v), d = std::sqrt(dd);
		float r = a_radius * kRadiusScale + kRadiusAdd;
		r += c.filterAngle * (d + r);
		if (c.paraboloid) {
			r *= 1.4143f;
			const float along = Dot(v, c.axis);
			if (dd - along * along <= r * r && (c.bothHalves || along < 0.0f))
				return false;
			if (c.bothHalves && std::abs(along) <= r + kSeamLeak)
				return false;
		} else {
			// Wholly outside the spot light's cone: it only changes the map where the mask is 0 either way.
			const float along = Dot(v, c.axis);
			if (std::sqrt(std::max(0.0f, dd - along * along)) * c.coneCos - along * c.coneSin > r)
				return true;
		}
		// The light inside the ball or next to it: the shadow covers everything.
		if (!(d - r > 1.0f + 0.001f * d))
			return false;
		// No branches: which plane decides changes from caster to caster. slack: the ball, and the rounding of what is stretched without end.
		const float slack = r + kEdgeSlack * d;
		unsigned outside = 0, mirrorOutside = !c.mirrored;
		for (int i = 0; i < Context::kPlanes; ++i) {
			const float side = c.lightSide[i], step = Dot(c.normal[i], v);
			outside |= static_cast<unsigned>(side + step + r < 0.0f) & static_cast<unsigned>(step + slack < 0.0f);
			mirrorOutside |= static_cast<unsigned>(side < 0.0f) & static_cast<unsigned>(slack - step < 0.0f);
		}
		for (int i = 0; i < c.edges; ++i) {
			const float step = Dot(c.edge[i], v);
			outside |= static_cast<unsigned>(step + slack < 0.0f);
			mirrorOutside |= static_cast<unsigned>(slack - step < 0.0f);
		}
		return (outside & mirrorOutside) != 0;
	}

	/// The geometric half of the decision, both rules.
	[[nodiscard]] inline bool CastsNothingVisible(const Context& a_context, const Vec3& a_center, float a_radius)
	{
		if (a_context.rule == Rule::kShadowVolume)
			return ShadowMissesView(a_context, a_center, a_radius);
		if (a_context.rule != Rule::kSmallFar || !(a_radius > 0.0f))
			return false;
		const Vec3 d = a_context.eye - a_center;
		const float distance = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
		return a_radius < a_context.slope * distance;
	}

	/// Why a caster the geometry would leave out is drawn all the same.
	enum class Keep : std::uint8_t
	{
		kNone,
		kCharacter,  ///< part of a character, or (lights) whose part it is cannot be told
		kUncertain   ///< its bound or its target cannot be relied on
	};

	enum class Verdict : std::uint8_t
	{
		kDraw,
		kDrawCharacter,  ///< drawn only because of Keep::kCharacter
		kCull
	};

	/// The decision. a_keep (a callable returning Keep) runs only for casters the geometry would leave out.
	template <class KeepFn>
	[[nodiscard]] inline Verdict Judge(const Context& a_context, const Vec3& a_center, float a_radius, KeepFn&& a_keep)
	{
		if (!CastsNothingVisible(a_context, a_center, a_radius))
			return Verdict::kDraw;
		switch (a_keep()) {
		case Keep::kNone:
			return Verdict::kCull;
		case Keep::kCharacter:
			return Verdict::kDrawCharacter;
		default:
			return Verdict::kDraw;
		}
	}

	/// True when the two cameras differ by more than a fraction of the margins above: 1 unit, or 0.004 (0.23 degrees) at a view corner.
	[[nodiscard]] inline bool CamerasDiffer(const Camera& a, const Camera& b)
	{
		const Vec3 move = a.eye - b.eye;
		if (!(Dot(move, move) <= 1.0f))
			return true;
		const auto corner = [](const Camera& a_camera, bool a_right, bool a_top) {
			const Vec3 v = a_camera.forward + a_camera.right * (a_right ? a_camera.tanRight : a_camera.tanLeft) +
			               a_camera.up * (a_top ? a_camera.tanTop : a_camera.tanBottom);
			return v * (1.0f / std::sqrt(Dot(v, v)));
		};
		for (const bool right : { false, true })
			for (const bool top : { false, true }) {
				const Vec3 e = corner(a, right, top) - corner(b, right, top);
				if (!(Dot(e, e) <= 0.004f * 0.004f))
					return true;
			}
		return false;
	}

	/// Whose part a scene node is, from the references on its parents.
	enum class Owner : std::uint8_t
	{
		kCharacter,  ///< a node on the way to the root belongs to an actor
		kOther,      ///< the root was reached; there are references, none of them an actor
		kUnknown     ///< no reference anywhere, or the root was not reached
	};
	inline constexpr int kMaxParents = 64;  ///< more than any real chain: stops a loop

	/// a_reference(node): 0 no reference, 1 a reference that is not an actor, 2 an actor.
	template <class Node, class ParentFn, class ReferenceFn>
	[[nodiscard]] inline Owner FindOwner(const Node* a_node, ParentFn&& a_parent, ReferenceFn&& a_reference)
	{
		bool referenced = false;
		for (int i = 0; i < kMaxParents; ++i) {
			if (!a_node)
				return referenced ? Owner::kOther : Owner::kUnknown;
			const int reference = a_reference(a_node);
			if (reference == 2)
				return Owner::kCharacter;
			referenced = referenced || reference == 1;
			a_node = a_parent(a_node);
		}
		return Owner::kUnknown;
	}

#pragma float_control(pop)
}
