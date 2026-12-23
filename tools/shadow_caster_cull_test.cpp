// Offline check of src/Utils/ShadowCasterCull.h (which shadow casters are left out of a shadow map).
//  1. Random counterexamples: for casters the rule leaves out, positions whose mask they can change (spot, spot mirrored behind the light,
//     hemisphere and omni maps with their straight-line rasterisation, the mask's filter) are never inside the view, at any distance from the
//     light. The adversary uses up the declared margins (view, plane offset, bound), so the test is tight, not merely passed by the slack.
//  2. The far-cascade rule gives the answer of the 54x code for every input, and its character rule for chains that code could follow.
//  3. Edge cases, the owner search, the camera comparison.
// Build (x64 Native Tools prompt, in the repo): cl /std:c++latest /EHsc /O2 /W4 /WX /nologo /I src tools\shadow_caster_cull_test.cpp
// (also with /fp:fast, as the plugin). Run: shadow_caster_cull_test.exe [pairs per kind, default 6000000] | bench
#include "Utils/ShadowCasterCull.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <random>
#include <vector>

using namespace ShadowCasterCull;

namespace
{
	int g_failures = 0;
	void Check(bool a_ok, const char* a_what)
	{
		if (!a_ok) {
			++g_failures;
			std::printf("FAIL %s\n", a_what);
		}
	}

	std::mt19937_64 g_rng(54);
	double U(double a, double b) { return std::uniform_real_distribution<double>(a, b)(g_rng); }
	double LogU(double a, double b) { return std::exp(U(std::log(a), std::log(b))); }

	// The adversary works in double precision.
	struct D3
	{
		double x, y, z;
	};
	D3 operator+(D3 a, D3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
	D3 operator-(D3 a, D3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
	D3 operator*(D3 a, double s) { return { a.x * s, a.y * s, a.z * s }; }
	double DotD(D3 a, D3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
	double Len(D3 a) { return std::sqrt(DotD(a, a)); }
	D3 Cross(D3 a, D3 b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
	D3 ToD(Vec3 a) { return { a.x, a.y, a.z }; }
	Vec3 ToF(D3 a) { return { static_cast<float>(a.x), static_cast<float>(a.y), static_cast<float>(a.z) }; }
	D3 RandomUnit()
	{
		for (;;) {
			const D3 v{ U(-1, 1), U(-1, 1), U(-1, 1) };
			const double l = Len(v);
			if (l > 0.05 && l < 1.0)
				return v * (1.0 / l);
		}
	}
	void Frame(D3 a_forward, D3& o_right, D3& o_up)
	{
		const D3 helper = std::abs(a_forward.z) < 0.9 ? D3{ 0, 0, 1 } : D3{ 0, 1, 0 };
		o_right = Cross(a_forward, helper);
		o_right = o_right * (1.0 / Len(o_right));
		o_up = Cross(o_right, a_forward);
	}
	/// a_dir turned by up to a_angle.
	D3 Turn(D3 a_dir, double a_angle)
	{
		D3 r, u;
		Frame(a_dir, r, u);
		const double a = U(0, a_angle), p = U(0, 6.2831853);
		return a_dir * std::cos(a) + (r * std::cos(p) + u * std::sin(p)) * std::sin(a);
	}

	Camera RandomCamera(D3 a_eye)
	{
		Camera c;
		D3 r, u;
		const D3 f = RandomUnit();
		Frame(f, r, u);
		const double roll = U(0, 6.2831853);
		const D3 r2 = r * std::cos(roll) + u * std::sin(roll), u2 = u * std::cos(roll) - r * std::sin(roll);
		c.eye = ToF(a_eye), c.forward = ToF(f), c.right = ToF(r2), c.up = ToF(u2);
		const double pick = U(0, 1);
		const double tx = pick < 0.1 ? LogU(0.002, 0.05) : pick < 0.2 ? LogU(2, 40) : U(0.3, 1.6), ty = tx * U(0.3, 1.1);
		c.tanLeft = static_cast<float>(-tx * U(0.9, 1.0)), c.tanRight = static_cast<float>(tx);
		c.tanTop = static_cast<float>(ty), c.tanBottom = static_cast<float>(-ty);
		return c;
	}

	/// Inside the view grown to (almost) the declared margins: what the rule promises to keep clear. Where the rule says the view does not reach
	/// behind a spot light at all, the promise for receivers behind it is the widened view without the plane offset.
	bool InGrownView(const Camera& a_c, D3 a_p, bool a_offset)
	{
		const D3 q = a_p - ToD(a_c.eye);
		const D3 f = ToD(a_c.forward), r = ToD(a_c.right), u = ToD(a_c.up);
		const auto grow = [](double t, double s) { return t + s * 0.9999 * (std::abs(t) * 0.05 + 0.02); };
		const double off = a_offset ? 16.0 * 0.995 - 0.05 : 0.0;
		const auto inside = [&](D3 n) { return DotD(n, q) / Len(n) + off > 0.0; };
		return inside(r - f * grow(a_c.tanLeft, -1)) && inside(f * grow(a_c.tanRight, 1) - r) && inside(f * grow(a_c.tanTop, 1) - u) &&
		       inside(u - f * grow(a_c.tanBottom, -1)) && DotD(f, q) + off > 0.0;
	}

	enum class Kind
	{
		kSpot,
		kHemisphere,
		kOmni,
		kCount
	};
	const char* const kNames[] = { "spot", "hemisphere", "omni" };

	struct Tally
	{
		std::uint64_t scenes = 0, casters = 0, culled = 0, points = 0, mirrored = 0, seam = 0, bad = 0;
	};

	/// Stereographic (paraboloid) map of a direction: axis coordinates (x, y, z), half s = +1 / -1.
	bool ParaboloidPoint(D3 a_v, double a_s, double& o_u, double& o_w)
	{
		const double l = Len(a_v);
		const D3 h = a_v * (1.0 / l) + D3{ 0, 0, a_s };
		if (std::abs(h.z) < 1e-9)
			return false;
		o_u = h.x / h.z, o_w = h.y / h.z;
		return true;
	}

	/// The direction a paraboloid map shows at (u, w) in half s.
	D3 ParaboloidDirection(double a_u, double a_w, double a_s)
	{
		const double t = a_u * a_u + a_w * a_w;
		return { a_s * 2 * a_u / (1 + t), a_s * 2 * a_w / (1 + t), a_s * (1 - t) / (1 + t) };
	}

	void Attack(Kind a_kind, std::uint64_t a_wanted, Tally& o_t)
	{
		while (o_t.points < a_wanted) {
			++o_t.scenes;
			const double world = U(0, 1) < 0.2 ? 100000.0 : 3000.0;
			const D3 at{ U(-world, world), U(-world, world), U(-3000, 3000) };
			Light l;
			const double size = U(0, 1) < 0.1 ? LogU(8000, 250000) : LogU(150, 8000);  // of the scene around the light
			const D3 axis = RandomUnit();
			const double cone = U(0, 1) < 0.2 ? LogU(1.5, 8) : U(0.1, 1.5);  // spot: tangent of the half-angle its mask ends at
			const float map = static_cast<float>(512 << static_cast<int>(U(0, 4))), poisson = static_cast<float>(U(0, 1) < 0.3 ? 0.0 : U(0, 8)), tangent = static_cast<float>(cone);
			l = a_kind == Kind::kSpot ? SpotLight(ToF(at), ToF(axis), -tangent, tangent, tangent * 0.8f, -tangent * 0.8f, 1.0f, map, poisson) :
			                            ParaboloidLight(ToF(at), ToF(axis), a_kind == Kind::kOmni, map, poisson);
			const double coneCos = 1.0 / std::sqrt(1.0 + cone * cone);
			// The eye anywhere around the light, sometimes on top of it or looking from inside the shadows.
			const Camera cam = RandomCamera(at + RandomUnit() * (U(0, 1) < 0.1 ? LogU(1, 60) : U(0, 1) < 0.7 ? U(0, 1.2) * std::min(size, 9000.0) : LogU(50, 20000)));
			const Context ctx = ShadowVolume(cam, l);
			if (ctx.rule != Rule::kShadowVolume) {
				Check(false, "a valid camera and light give no rule");
				return;
			}
			D3 right, up;
			Frame(axis, right, up);
			for (int n = 0; n < 40; ++n) {
				++o_t.casters;
				const double radius = LogU(1, 1500);
				// Often just past the edge of the ball round the light, or grazing it.
				const double dist = U(0, 1) < 0.3 ? radius * U(1.0, 1.6) + 2 : U(0, 1.05) * std::min(size, 9000.0);
				// An omni light's maps meet along +up / -up: half of the casters there.
				const bool nearSeam = a_kind == Kind::kOmni && U(0, 1) < 0.5;
				const D3 towards = a_kind == Kind::kSpot && U(0, 1) < 0.9 ? Turn(axis, 1.3 * std::atan(cone)) :
				                   nearSeam                               ? Turn(up * (U(0, 1) < 0.5 ? 1.0 : -1.0), std::min(1.5, 1.2 * radius / dist + 0.02)) :
				                                                            RandomUnit();
				const Vec3 center = ToF(at + towards * dist);
				const float fr = static_cast<float>(radius);
				if (!ShadowMissesView(ctx, center, fr))
					continue;
				++o_t.culled;
				const double r = radius * 1.0199 + 1.99;  // the declared bound margin, used up
				const D3 c = ToD(center) - ToD(l.position);
				for (int k = 0; k < 24; ++k) {
					D3 dir;         // from the light to the receiver as the map sees it
					double depth;   // nearest distance at which the map stores the caster in that direction
					bool behind = false, seam = false;
					if (a_kind == Kind::kSpot) {
						const D3 q = c + RandomUnit() * (r * (U(0, 1) < 0.8 ? 1.0 : U(0, 1)));
						depth = Len(q);
						dir = q * (1.0 / depth);
						behind = U(0, 1) < 0.5;
						if (behind) {
							// Receivers behind the light's plane read the map mirrored through the light, whatever the caster's depth.
							if (DotD(dir, axis) <= 1e-6)
								continue;
							depth = 0.0;
						}
						dir = Turn(dir, l.filterAngle * 0.999);
						if (behind) {
							dir = dir * -1.0;
							if (DotD(dir, axis) >= 0.0)
								continue;
						}
						if (DotD(dir, axis) * (behind ? -1.0 : 1.0) < coneCos)
							continue;  // the mask is 0 there with and without the caster (and nothing behind the light is drawn into its map)
					} else {
						// A triangle of the caster, drawn with straight edges between its projected corners.
						const double s = a_kind == Kind::kOmni && U(0, 1) < 0.5 ? -1.0 : 1.0;
						double u[3], w[3], d[3], z[3];
						bool ok = true;
						for (int i = 0; i < 3; ++i) {
							const D3 q = c + RandomUnit() * (r * (U(0, 1) < 0.8 ? 1.0 : U(0, 1)));
							const D3 a{ DotD(q, right), DotD(q, up), DotD(q, axis) };
							ok = ok && ParaboloidPoint(a, s, u[i], w[i]);
							d[i] = Len(q), z[i] = a.z;
						}
						double b0 = U(0, 1), b1 = U(0, 1);
						if (b0 + b1 > 1)
							b0 = 1 - b0, b1 = 1 - b1;
						if (U(0, 1) < 0.5)
							b1 = 1 - b0;  // on an edge
						const double b2 = 1 - b0 - b1;
						const double pu = b0 * u[0] + b1 * u[1] + b2 * u[2], pw = b0 * w[0] + b1 * w[1] + b2 * w[2];
						if (!ok || s * (b0 * z[0] + b1 * z[1] + b2 * z[2]) < -1.0 || pu * pu + pw * pw > 1.02)
							continue;
						depth = b0 * d[0] + b1 * d[1] + b2 * d[2];
						D3 a = ParaboloidDirection(pu, pw, s);
						// Next to the seam the other half's receivers read this texel too: those within a texel of it, and those up to 1 unit behind
						// their half's plane, whose lookup runs past the seam by as much.
						const double past = std::abs(1.0 - pw);
						if (a_kind == Kind::kOmni && (past <= 4.0 / map || past * depth <= 1.0) && U(0, 1) < 0.7) {
							const D3 other = ParaboloidDirection(pu, past <= 4.0 / map && U(0, 1) < 0.5 ? 1.0 - U(0, 4.0 / map) : 1.0 + past, -s);
							if (-s * other.z * depth >= -1.0) {
								a = other;
								++o_t.seam;
								seam = true;
							}
						}
						dir = Turn(right * a.x + up * a.y + axis * a.z, l.filterAngle * 0.999);
					}
					// Any distance: a pixel can be a wall far beyond the light's radius, or the sky at the far plane.
					const double range = seam || U(0, 1) < 0.15 ? depth : U(0, 1) < 0.3 ? depth + LogU(1, 1e6) : U(depth, 4 * size);
					D3 p = ToD(l.position) + dir * range;
					p = p + RandomUnit() * (l.filterOffset * 0.999);
					++o_t.points;
					o_t.mirrored += behind;
					if (InGrownView(cam, p, !behind || ctx.mirrored) && ++o_t.bad <= 3)
						std::printf("  %s: caster r %.2f at %.1f from the light, scene %.0f, receiver at %.1f%s is in the view\n", kNames[static_cast<int>(a_kind)], radius,
							Len(c), size, range, behind ? " (mirrored)" : seam ? " (across the seam)" : "");
				}
			}
		}
	}

	// ---- the 54x far-cascade rule (Batch39Engine.cpp at 1928a2c6d), kept here as the reference ----
	// The distance came from CommonLib (NiPoint3::GetDistance), which is not built with /fp:fast.
#pragma float_control(precise, on, push)
	bool Reference54xCull(const Vec3& a_center, float a_radius, const Vec3& a_eye, float a_slope, bool a_character)
	{
		if (!(a_radius > 0.0f))
			return false;
		const float dx = a_eye.x - a_center.x, dy = a_eye.y - a_center.y, dz = a_eye.z - a_center.z;
		const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
		return !(!(a_radius < a_slope * distance) || a_character);
	}
#pragma float_control(pop)

	void FarCascade(std::uint64_t a_count)
	{
		std::uint64_t differ = 0, culled = 0;
		const float odd[] = { 0.0f, -1.0f, std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN(), 1e-30f, 1e30f };
		for (std::uint64_t i = 0; i < a_count; ++i) {
			const Vec3 eye = ToF({ U(-200000, 200000), U(-200000, 200000), U(-20000, 20000) });
			const double distance = LogU(10, 60000);
			Vec3 center = ToF(ToD(eye) + RandomUnit() * distance);
			float radius = static_cast<float>(distance * 0.03 * (i % 2 ? U(0.2, 3.0) : 1.0 + U(-1e-6, 1e-6)));  // half of them on the threshold
			if (i % 64 == 0)
				radius = odd[(i / 64) % 6];
			if (i % 1024 == 5)
				center.x = odd[(i / 1024) % 6];
			const bool character = i % 5 == 0;
			const bool mine = Judge(SmallFar(eye, 0.03f), center, radius, [&] { return character ? Keep::kCharacter : Keep::kNone; }) == Verdict::kCull;
			const bool reference = Reference54xCull(center, radius, eye, 0.03f, character);
			differ += mine != reference;
			culled += mine;
		}
		std::printf("far cascade: %llu inputs, %llu culled, %llu differ from 54x\n", static_cast<unsigned long long>(a_count), static_cast<unsigned long long>(culled),
			static_cast<unsigned long long>(differ));
		Check(differ == 0, "the far-cascade rule is not 54x's");
	}

	struct Node
	{
		Node* parent = nullptr;
		int reference = 0;
	};
	Owner OwnerOf(const Node* a_node)
	{
		return FindOwner(a_node, [](const Node* n) { return static_cast<const Node*>(n->parent); }, [](const Node* n) { return n->reference; });
	}

	void Owners()
	{
		std::vector<Node> chain(200);
		const auto link = [&](int a_length) {
			for (auto& n : chain)
				n = {};
			for (int i = 0; i + 1 < a_length; ++i)
				chain[i].parent = &chain[i + 1];
		};
		for (int length = 1; length < kMaxParents; ++length) {
			for (int at = 0; at < length; ++at) {
				link(length);
				chain[at].reference = 2;
				Check(OwnerOf(&chain[0]) == Owner::kCharacter, "an actor on the way to the root is found at any depth");
				if (at > 0) {
					chain[at / 2].reference = at / 2 == at ? 2 : 1;
					Check(OwnerOf(&chain[0]) == Owner::kCharacter, "an actor above another reference is found");
				}
				link(length);
				chain[at].reference = 1;
				Check(OwnerOf(&chain[0]) == Owner::kOther, "a reference that is not an actor");
			}
			link(length);
			Check(OwnerOf(&chain[0]) == Owner::kUnknown, "no reference");
		}
		link(40);
		chain[39].reference = 2;
		Check(OwnerOf(&chain[0]) == Owner::kCharacter, "an actor 39 parents up is found (54x stopped at 12)");
		link(100);
		chain[5].reference = 1;
		Check(OwnerOf(&chain[0]) == Owner::kUnknown, "a chain longer than the cap is unknown");
		link(10);
		chain[9].parent = &chain[3];
		chain[4].reference = 1;
		Check(OwnerOf(&chain[0]) == Owner::kUnknown, "a loop ends and is unknown");
		Check(OwnerOf(nullptr) == Owner::kUnknown, "no node");
	}

	Camera Plain(float a_tan = 1.0f)
	{
		Camera c;
		c.forward = { 0, 1, 0 }, c.right = { 1, 0, 0 }, c.up = { 0, 0, 1 };
		c.tanLeft = -a_tan, c.tanRight = a_tan, c.tanTop = a_tan * 0.6f, c.tanBottom = -a_tan * 0.6f;
		return c;
	}

	void Edges()
	{
		const float nan = std::numeric_limits<float>::quiet_NaN(), inf = std::numeric_limits<float>::infinity();
		Light l = SpotLight({ 0, 0, 0 }, { 1, 0, 0 }, -1, 1, 1, -1, 1.0f, 4096, 4);
		const Camera view = Plain();
		const auto culls = [&](const Camera& a_c, const Light& a_l, Vec3 a_p, float a_r) { return CastsNothingVisible(ShadowVolume(a_c, a_l), a_p, a_r); };
		// A spot light shines along +x from the origin: casters outside its 45-degree cone are culled wherever the view is.
		Check(culls(view, l, { 300, 700, 0 }, 40), "a caster outside the spot light's cone is culled");
		Check(!culls(view, l, { 300, 340, 0 }, 40), "a caster across the rim of the cone is drawn");
		// The pixel behind a pane can lie far outside the light's radius.
		{
			const Light lamp = ParaboloidLight({ -2000, 1000, 0 }, { 0, 0, -1 }, true, 4096, 4);
			Check(!culls(view, lamp, { -2100, 1173.2f, 0 }, 5), "a caster whose shadow enters the view only 3500 units from the light is drawn");
			Light beam = SpotLight({ -2000, 1000, 0 }, { -0.5f, 0.8660254f, 0 }, -1, 1, 1, -1, 1.0f, 4096, 4);
			Check(!culls(view, beam, { -2100, 1173.2f, 0 }, 5), "the same for a spot light");
			Check(!culls(view, lamp, { -2000.0f - 100.0f * 1.02f, 1000.0f + 100.0f, 0 }, 5), "a shadow that runs along the edge of the view for ever is drawn");
		}
		// A nearly half-space spot light behind and to the right of the eye, aimed at the middle of the view.
		l.coneTangent = 50.0f, l.axis = { -0.70710678f, 0.70710678f, 0 };
		l.position = { 500, -500, 0 };
		Check(culls(view, l, { 140, -672, 0 }, 20), "a caster whose shadow runs away from the view is culled");
		Check(!culls(view, l, { 500, -100, 0 }, 20), "a caster between the light and the view is drawn");
		Check(!culls(view, l, { 520, -500, 0 }, 30), "a caster around the light is drawn");
		Check(!culls(view, l, { 500, -500, 0 }, 0.5f), "a caster at the light is drawn");
		for (const float bad : { 0.0f, -1.0f, nan, inf })
			Check(!culls(view, l, { 140, -672, 0 }, bad), "a caster with an unusable radius is drawn");
		for (const float bad : { nan, inf, -inf })
			Check(!culls(view, l, { bad, -500, 0 }, 20), "a caster with an unusable centre is drawn");
		// The light inside the view: only casters whose shadow leaves it are culled.
		Light in = l;
		in.position = { 0, 1000, 0 };
		in.axis = { 0, 0, -1 };
		Check(!culls(view, in, { 0, 1000, -200 }, 20), "light in the view: a caster in the view is drawn");
		Check(!culls(view, in, { 0, 1100, -200 }, 20), "light in the view: a caster below it is drawn");
		// A caster across the eye's plane.
		Check(!culls(view, l, { 0, 0, 0 }, 100), "a caster around the eye is drawn");
		Check(!culls(view, l, { 200, -40, 0 }, 100), "a caster across the eye's plane is drawn");
		// Very wide and very narrow views.
		Check(!culls(Plain(200.0f), l, { 400, 100, 0 }, 20), "wide view: a caster in it is drawn");
		Check(!culls(Plain(0.0005f), l, { 0, 2000, 0 }, 5), "narrow view: a caster in it is drawn");
		Check(!culls(Plain(0.0005f), l, { 250, 750, 0 }, 5), "narrow view: a caster whose shadow crosses it is drawn");
		// Unusable cameras and lights: no rule.
		for (const float bad : { nan, inf }) {
			Camera c = view;
			c.eye.x = bad;
			Check(ShadowVolume(c, l).rule == Rule::kOff, "camera position");
			c = view, c.tanRight = bad;
			Check(ShadowVolume(c, l).rule == Rule::kOff, "camera view");
			c = view, c.forward.z = bad;
			Check(ShadowVolume(c, l).rule == Rule::kOff, "camera axes");
			Light b = l;
			b.position.y = bad;
			Check(ShadowVolume(view, b).rule == Rule::kOff, "light position");
			Check(!SpotLight(l.position, l.axis, -1, 1, 1, -1, bad, 4096, 4).usable, "falloff");
			Check(!SpotLight(l.position, l.axis, -1, 1, bad, -1, 1, 4096, 4).usable, "spot view");
			Check(ShadowVolume(view, SpotLight(l.position, l.axis, -1, 1, 1, -1, 1, 4096, bad)).rule == Rule::kOff, "filter radius");
			Check(ShadowVolume(view, ParaboloidLight(l.position, l.axis, true, 4096, bad)).rule == Rule::kOff, "omni filter radius");
			b = l, b.coneTangent = bad;
			Check(ShadowVolume(view, b).rule == Rule::kOff, "light cone");
			b = l, b.filterAngle = bad;
			Check(ShadowVolume(view, b).rule == Rule::kOff, "filter");
		}
		for (const float bad : { 0.0f, -1.0f })
			Check(!SpotLight(l.position, l.axis, -1, 1, 1, -1, bad, 4096, 4).usable, "a spot light whose mask does not fade to 0 is not tested");
		Check(!SpotLight(l.position, l.axis, -1, 1, 1, -1, 1, 0, 4).usable && !ParaboloidLight(l.position, l.axis, false, 0, 4).usable, "no shadow map");
		// The filter: 6 texels of 4096 at the default radius of 4.
		Check(std::abs(SpotLight(l.position, l.axis, -0.5f, 0.5f, 0.5f, -0.5f, 1, 4096, 4).filterAngle - 6.0f / 4096) < 1e-7f, "spot filter");
		Check(std::abs(ParaboloidLight(l.position, l.axis, false, 4096, 4).filterAngle - 24.0f / 4096) < 1e-7f, "hemisphere filter");
		Check(std::abs(ParaboloidLight(l.position, l.axis, true, 4096, 4).filterAngle - 48.0f / 4096) < 1e-7f, "omni filter");
		Check(ShadowVolume(Camera{}, l).rule == Rule::kOff, "an empty camera");
		Check(ShadowVolume(view, Light{}).rule == Rule::kOff, "an empty light");
		Check(!CastsNothingVisible(Context{}, { 1e6f, 0, 0 }, 1.0f), "no rule culls nothing");
		// Both halves of an omni light: casters round either pole of the axis are drawn, for a hemisphere light only round the undrawn one.
		Light half = l;
		half.paraboloid = true, half.coneTangent = 0, half.axis = { 0, -1, 0 }, half.position = { 0, -4000, 0 };
		const Vec3 ahead{ 0, -4400, 0 };  // on the axis, away from the view
		Check(culls(view, half, ahead, 50), "hemisphere light: a caster on its axis, shadow away from the view");
		half.axis = { 0, 1, 0 };
		Check(!culls(view, half, ahead, 50), "hemisphere light: a caster round the far pole is drawn");
		half.bothHalves = true;
		Check(!culls(view, half, ahead, 50), "omni light: far pole of the first half");
		half.axis = { 0, -1, 0 };
		Check(!culls(view, half, ahead, 50), "omni light: far pole of the second half");
		// The seam between an omni light's two maps: a caster near the plane between them is drawn wherever its own shadow goes.
		{
			const Vec3 lamp{ 0, -4000, 0 };
			const Context omni = ShadowVolume(view, ParaboloidLight(lamp, { 0, 0, 1 }, true, 4096, 4));
			const Context hemisphere = ShadowVolume(view, ParaboloidLight(lamp, { 0, 0, 1 }, false, 4096, 4));
			Check(CastsNothingVisible(hemisphere, { 0, -4400, 0 }, 20), "hemisphere light: no seam, a caster beside it is culled");
			Check(!CastsNothingVisible(omni, { 0, -4400, 0 }, 20), "omni light: a caster across the plane between its halves is drawn");
			Check(!CastsNothingVisible(omni, { 0, -4400, 41 }, 20), "omni light: a caster within the leak of that plane is drawn");
			Check(!CastsNothingVisible(omni, { 0, -4400, -41 }, 20), "the same below it");
			Check(CastsNothingVisible(omni, { 0, -4400, 80 }, 20), "omni light: a caster clear of that plane is culled");
			Check(CastsNothingVisible(omni, { 0, -4400, -80 }, 20), "the same below it");
		}
		// The keep rule runs only for casters the geometry leaves out, and each answer.
		const Context ctx = ShadowVolume(view, l);
		int asked = 0;
		Check(Judge(ctx, { 500, -100, 0 }, 20, [&] { ++asked; return Keep::kNone; }) == Verdict::kDraw && asked == 0, "drawn casters are not asked for their owner");
		Check(Judge(ctx, { 140, -672, 0 }, 20, [&] { ++asked; return Keep::kNone; }) == Verdict::kCull && asked == 1, "culled");
		Check(Judge(ctx, { 140, -672, 0 }, 20, [] { return Keep::kCharacter; }) == Verdict::kDrawCharacter, "a character's part is drawn");
		Check(Judge(ctx, { 140, -672, 0 }, 20, [] { return Keep::kUncertain; }) == Verdict::kDraw, "an uncertain caster is drawn");
		// Camera comparison.
		Camera other = view;
		Check(!CamerasDiffer(view, other), "the same camera");
		other.eye.x += 0.5f;
		Check(!CamerasDiffer(view, other), "half a unit is within the margin");
		other.eye.x += 1.0f;
		Check(CamerasDiffer(view, other), "1.5 units differ");
		other = view, other.tanRight *= 1.02f;
		Check(CamerasDiffer(view, other), "a 2% wider view differs");
		other = view, other.forward = ToF({ std::sin(0.01), std::cos(0.01), 0 }), other.right = ToF({ std::cos(0.01), -std::sin(0.01), 0 });
		Check(CamerasDiffer(view, other), "a view turned by 0.6 degrees differs");
		other = view, other.eye.z = nan;
		Check(CamerasDiffer(view, other), "an unusable camera differs");
	}

	void Bench()
	{
		std::vector<Vec3> centers(4096);
		std::vector<float> radii(4096);
		for (size_t i = 0; i < centers.size(); ++i)
			centers[i] = ToF(RandomUnit() * U(50, 4000)), radii[i] = static_cast<float>(LogU(2, 300));
		// Owner chains of 24 nodes, no two next to each other in memory (a held weapon's; a static has about 8).
		constexpr size_t kChain = 24;
		std::vector<Node> pool(centers.size() * kChain);
		std::vector<Node*> order(pool.size());
		for (size_t i = 0; i < pool.size(); ++i)
			order[i] = &pool[i];
		std::shuffle(order.begin(), order.end(), g_rng);
		std::vector<const Node*> starts(centers.size());
		for (size_t i = 0; i < starts.size(); ++i) {
			starts[i] = order[i * kChain];
			for (size_t k = 0; k + 1 < kChain; ++k)
				order[i * kChain + k]->parent = order[i * kChain + k + 1];
			order[i * kChain + kChain - 1]->reference = 1;
		}
		const auto run = [&](const char* a_name, auto&& a_fn) {
			double best = 1e9;
			std::uint64_t sum = 0;
			for (int rep = 0; rep < 60; ++rep) {
				const auto t0 = std::chrono::steady_clock::now();
				for (int pass = 0; pass < 8; ++pass)
					for (size_t i = 0; i < centers.size(); ++i)
						sum += a_fn(i);
				best = std::min(best, std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count() / (8.0 * static_cast<double>(centers.size())));
			}
			std::printf("bench %-52s %.1f ns per caster (%.0f%% culled)\n", a_name, best, 100.0 * static_cast<double>(sum) / (60.0 * 8 * static_cast<double>(centers.size())));
		};
		for (const bool omni : { false, true }) {
			const Vec3 at{ 100, -300, 200 }, axis{ 0.6f, 0.0f, -0.8f };
			const Light l = omni ? ParaboloidLight(at, axis, true, 4096, 4) : SpotLight(at, axis, -6, 6, 6, -6, 1, 4096, 4);
			const Context ctx = ShadowVolume(Plain(), l);
			run(omni ? "omni light, geometry only" : "spot light, geometry only", [&](size_t i) { return Judge(ctx, centers[i], radii[i], [] { return Keep::kNone; }) == Verdict::kCull; });
			run(omni ? "omni light, with the owner search" : "spot light, with the owner search", [&](size_t i) {
				return Judge(ctx, centers[i], radii[i], [&] { return OwnerOf(starts[i]) == Owner::kOther ? Keep::kNone : Keep::kCharacter; }) == Verdict::kCull;
			});
		}
		run("owner search alone, 24 parents spread over 1.5 MB", [&](size_t i) { return OwnerOf(starts[i]) == Owner::kOther; });
		const Context sun = SmallFar({ 0, 0, 0 }, 0.03f);
		run("far cascade, geometry only", [&](size_t i) { return Judge(sun, centers[i], radii[i], [] { return Keep::kNone; }) == Verdict::kCull; });
	}
}

int main(int argc, char** argv)
{
	if (argc > 1 && !std::strcmp(argv[1], "bench")) {
		Bench();
		return 0;
	}
	const std::uint64_t pairs = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 6000000ull;
	Edges();
	Owners();
	FarCascade(pairs);
	for (int k = 0; k < static_cast<int>(Kind::kCount); ++k) {
		Tally t;
		Attack(static_cast<Kind>(k), pairs, t);
		std::printf("%-10s %llu scenes, %llu casters, %llu culled (%.0f%%), %llu shadow points checked (%llu mirrored, %llu across the seam), %llu in the view\n", kNames[k],
			static_cast<unsigned long long>(t.scenes), static_cast<unsigned long long>(t.casters), static_cast<unsigned long long>(t.culled),
			100.0 * static_cast<double>(t.culled) / static_cast<double>(t.casters), static_cast<unsigned long long>(t.points),
			static_cast<unsigned long long>(t.mirrored), static_cast<unsigned long long>(t.seam), static_cast<unsigned long long>(t.bad));
		Check(t.bad == 0, "a culled caster's shadow is in the view");
		Check(t.culled * 20 > t.casters, "the rule culls almost nothing: the test proves nothing");
	}
	std::printf(g_failures ? "%d FAILED\n" : "all passed\n", g_failures);
	return g_failures ? 1 : 0;
}
