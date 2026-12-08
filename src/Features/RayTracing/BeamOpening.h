#pragma once

// (53am) Window Beams: Softness From the Opening -- the opening fit (header-only: the plugin and the offline harness share it).
//
// A window beam is a static engine spot light far outside the room (Window Shadows Ultimate). Its light reaches the room through an
// opening (a roof hole, a window). The sky seen through that opening is the real emitter: its angular size depends on where the
// receiver stands (largest right under it). TracePointLightsCS answers kProbeRays probe rays per probe slot (an 8 x 8 group past the
// 53s wall-test group), from the light along directions spread over the spot's cone (a Vogel disc in the cone's tangent plane):
// each ray runs from where it enters the interior's box until its first hit, culling back faces (the mirror of the beam rays'
// kBeamCull, which run the other way) -- exactly the surfaces that block the beam rays. The hits split into two layers: the near
// one is the occluder the opening is cut into (the roof / wall seen from outside), the far one the room behind it. The far rays'
// directions, taken at the occluder's depth, are the opening's footprint; its area (the share of the cone's rays) and its second
// moments give an area-preserving ellipse. Non-opaque (alpha-tested) candidates are not committed (see-through), but counted: a beam
// whose open rays cross cut-outs is a patterned window (Window Shadows Ultimate's window masks) and keeps its crisp angle.
//
// Per receiver P the trace takes the opening's solid angle Omega(P) (the equivalent disc of the same projected area seen from P:
// exact on the axis of a disc, the small-angle limit elsewhere) and samples a cone of the same solid angle around the direction to
// the light: tan(theta) = R_eq x sqrt(cos gamma) / r (r = |c - P|, cos gamma = n . (P - c) / r, n the occluder plane's normal
// toward the room). See PixelTan.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace RayTracingBeamOpening
{
	inline constexpr std::uint32_t kProbeRays = 64;      // one 8 x 8 group per probe slot
	inline constexpr std::uint32_t kProbeSlots = 2;      // probe slots per trace (groups (1, 0) and (2, 0))
	inline constexpr std::uint32_t kPasses = 2;          // passes per beam (two rotated Vogel sets: 128 rays)
	inline constexpr std::uint32_t kRaysPerWord = 3;     // 10 bits per ray: bit 9 = crossed a cut-out, bits 0 - 8 = depth code
	inline constexpr std::uint32_t kWordsPerProbe = 1 + (kProbeRays + kRaysPerWord - 1) / kRaysPerWord;  // token + 22 ray words
	inline constexpr std::uint32_t kWordBase = 10;       // free counter words 10 - 63 (TracePointLightsCS kOpeningWordBase; 8 / 9 are TraceHairCS's)
	static_assert(kWordBase + kProbeSlots * kWordsPerProbe <= 64);
	inline constexpr std::uint32_t kCodeNotEntered = 0;  // the ray never entered the interior's box
	inline constexpr std::uint32_t kCodeNoHit = 511;     // it left the box (or the light's range) without a hit: open
	inline constexpr std::uint32_t kCodeMax = 510;       // hits: 1 .. 510 = t / tNorm x 509 + 1
	inline constexpr double kGolden = 2.39996322972865332;  // the golden angle (radians)
	// The cone's largest half angle the trace uses (and the denoisers' reference tan with the feature on: blocked samples encode
	// blocker distance x tan / kTanMax). tan(20 deg).
	inline constexpr double kTanMax = 0.36397023426620234;

	/// A pass's region in the cone's unit disc (x tan of the cone = the tangent-plane offset): pass 0 the whole cone; pass 1 either the
	/// whole cone again (rotated) or, when pass 0 found a small opening, a zoom onto it (centre cx, cy, radius s).
	struct Region
	{
		double cx = 0.0, cy = 0.0, s = 1.0;
		bool Zoomed() const { return s < 0.999; }
	};

	/// Vogel point i (0 .. kProbeRays - 1) of pass a_pass in its region (TracePointLightsCS OpeningProbe: same expression).
	inline void ProbePoint(std::uint32_t a_i, std::uint32_t a_pass, const Region& a_region, double& o_x, double& o_y)
	{
		const double r = std::sqrt((static_cast<double>(a_i) + (a_pass ? 0.75 : 0.25)) / static_cast<double>(kProbeRays));
		const double phi = static_cast<double>(a_i) * kGolden + (a_pass ? 3.14159265358979324 : 0.0);
		o_x = a_region.cx + a_region.s * r * std::cos(phi);
		o_y = a_region.cy + a_region.s * r * std::sin(phi);
	}

	/// The tangent basis of the cone axis a_d (unit; TracePointLightsCS MakeSlotGeom's helper rule).
	inline void Basis(const double a_d[3], double o_t[3], double o_b[3])
	{
		const double h[3] = { std::abs(a_d[2]) < 0.999 ? 0.0 : 1.0, 0.0, std::abs(a_d[2]) < 0.999 ? 1.0 : 0.0 };
		double t[3] = { h[1] * a_d[2] - h[2] * a_d[1], h[2] * a_d[0] - h[0] * a_d[2], h[0] * a_d[1] - h[1] * a_d[0] };
		const double l = std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
		for (int k = 0; k < 3; ++k)
			o_t[k] = l > 0.0 ? t[k] / l : 0.0;
		o_b[0] = a_d[1] * o_t[2] - a_d[2] * o_t[1];
		o_b[1] = a_d[2] * o_t[0] - a_d[0] * o_t[2];
		o_b[2] = a_d[0] * o_t[1] - a_d[1] * o_t[0];
	}

	struct ProbeRay
	{
		double x = 0.0, y = 0.0;  // the unit-disc point (x tan of the cone = the direction's tangent-plane offset)
		std::uint32_t code = kCodeNotEntered;
		std::uint32_t pass = 0;
		bool zoomed = false;  // from a zoomed pass 1 (its own area per ray)
		bool cutout = false;
	};

	/// The rays of one probe slot from its counter words (token word first). Returns false when the token does not match.
	inline bool Unpack(const std::uint32_t* a_words, std::uint32_t a_token, std::uint32_t a_pass, const Region& a_region, std::vector<ProbeRay>& o_rays)
	{
		if (a_token == 0 || a_words[0] != a_token)
			return false;
		for (std::uint32_t i = 0; i < kProbeRays; ++i) {
			const std::uint32_t v = (a_words[1 + i / kRaysPerWord] >> (10u * (i % kRaysPerWord))) & 0x3FFu;
			ProbeRay ray;
			ProbePoint(i, a_pass, a_region, ray.x, ray.y);
			ray.code = v & 0x1FFu;
			ray.pass = a_pass;
			ray.zoomed = a_region.Zoomed();
			ray.cutout = (v & 0x200u) != 0u;
			o_rays.push_back(ray);
		}
		return true;
	}

	inline constexpr double kZoomMargin = 0.3;    // pass 0's ray spacing is ~0.22 of the cone's radius: the opening can reach this far past its open rays
	inline constexpr double kZoomBelow = 0.5;     // zoom only when the open rays' circle is under this share of the cone's radius
	inline double DepthOf(std::uint32_t a_code, double a_tNorm)
	{
		return (static_cast<double>(a_code) - 1.0) / static_cast<double>(kCodeMax - 1) * a_tNorm;
	}
	/// The deepest-layer split of a set of probe depths (the first gap of at least max(kGapMin, kGapShare x range)); 1e30 = one layer.
	inline double LayerThreshold(std::vector<double> a_ts);
	/// Pass 1's region from pass 0's rays: a zoom onto the open rays when they are few and close together, else the whole cone again.
	inline Region ZoomFrom(const std::vector<ProbeRay>& a_pass0, double a_tNorm)
	{
		std::vector<double> ts;
		for (const auto& r : a_pass0)
			if (r.code != kCodeNotEntered && r.code != kCodeNoHit)
				ts.push_back(DepthOf(r.code, a_tNorm));
		const double thr = LayerThreshold(ts);
		double sx = 0.0, sy = 0.0;
		std::uint32_t n = 0;
		for (const auto& r : a_pass0)
			if (r.code == kCodeNoHit || (r.code != kCodeNotEntered && DepthOf(r.code, a_tNorm) > thr)) {
				sx += r.x;
				sy += r.y;
				++n;
			}
		Region whole;
		if (thr > 1e29 || n == 0)
			return whole;
		const double cx = sx / n, cy = sy / n;
		double rad = 0.0;
		for (const auto& r : a_pass0)
			if (r.code == kCodeNoHit || (r.code != kCodeNotEntered && DepthOf(r.code, a_tNorm) > thr))
				rad = std::max(rad, std::sqrt((r.x - cx) * (r.x - cx) + (r.y - cy) * (r.y - cy)));
		if (rad >= kZoomBelow)
			return whole;
		const double s = rad + kZoomMargin;
		Region z;
		z.cx = cx;
		z.cy = cy;
		z.s = s;
		return z;
	}

	enum class Status : std::uint32_t
	{
		kNone = 0,       // not fitted yet
		kFitted = 1,     // an opening was found (centre, area, shape)
		kConeOpen = 2,   // nothing in the cone blocks: the opening is at least the cone at the box top (light above the box)
		kBlocked = 3,    // (almost) nothing gets through: no opening (the slider)
		kUnknown = 4,    // nothing blocks but the light is inside the box (the opening's size is unknown: the slider)
		kTooFew = 5,     // too few rays entered the box
	};

	struct FitInput
	{
		double tanW = 0.0;    // the spot cone's tan (the larger half width)
		double tNorm = 1.0;   // the depth code's scale (t = (code - 1) / 509 x tNorm)
		double hTop = 0.0;    // axial distance from the light to where the axis enters the box (0 = the light is inside)
		double hBottom = 0.0; // ... and to where it leaves it
		Region zoom;          // pass 1's region when it was zoomed
		std::vector<ProbeRay> rays;
	};

	struct Fit
	{
		Status status = Status::kNone;
		double h = 0.0;          // the occluder's axial depth from the light
		double mx = 0.0, my = 0.0;  // the opening's centre in the cone's tangent plane at depth h (units, along T / B)
		double area = 0.0;       // the opening's area (units^2) at depth h
		double rEq = 0.0;        // sqrt(area / pi)
		double a = 0.0, b = 0.0; // the area-preserving ellipse's semi-axes
		double angle = 0.0;      // its major axis angle from T (radians)
		double fill = 1.0;       // area / (pi x the moment ellipse's semi-axes): < kPatternFill = a fragmented opening
		double cutoutShare = 0.0;  // of the open rays, the share that crossed a cut-out
		double edgeShare = 0.0;  // of the outer ring's rays (r > 0.85), the open share (1 = the opening reaches past the cone)
		std::uint32_t total = 0, nearCount = 0, farCount = 0;
		bool masked = false;     // a patterned window (cut-outs): crisp
		bool patterned = false;  // a fragmented opening (lattice): crisp
		bool Soft() const { return (status == Status::kFitted || status == Status::kConeOpen) && !masked && !patterned && rEq > 0.0; }
	};

	inline constexpr double kGapMin = 128.0;     // the least depth gap between the occluder layer and the room behind it (units)
	inline constexpr double kGapShare = 0.15;    // ... or this share of the hits' depth range, the larger
	inline constexpr double kCutoutShare = 0.25;  // open rays crossing cut-outs from this share up: masked
	inline constexpr double kPatternFill = 0.55;  // fill below this: fragmented (patterned)

	inline double LayerThreshold(std::vector<double> a_ts)
	{
		if (a_ts.size() < 2)
			return 1e30;
		std::sort(a_ts.begin(), a_ts.end());
		const double gap = std::max(kGapMin, kGapShare * (a_ts.back() - a_ts.front()));
		for (std::size_t i = 0; i + 1 < a_ts.size(); ++i)
			if (a_ts[i + 1] - a_ts[i] >= gap)
				return 0.5 * (a_ts[i] + a_ts[i + 1]);
		return 1e30;
	}

	inline Fit FitOpening(const FitInput& a_in)
	{
		Fit f;
		struct Hit
		{
			double t, axial, x, y;
			bool cutout, open, zoomed;
		};
		std::vector<Hit> hits;
		hits.reserve(a_in.rays.size());
		bool anyZoom = false;
		for (const auto& r : a_in.rays) {
			if (r.code == kCodeNotEntered)
				continue;
			const double rr = std::sqrt(r.x * r.x + r.y * r.y) * a_in.tanW;
			const double cosA = 1.0 / std::sqrt(1.0 + rr * rr);
			Hit h;
			h.open = r.code == kCodeNoHit;
			h.t = h.open ? 1e30 : DepthOf(r.code, a_in.tNorm);
			h.axial = h.open ? 1e30 : h.t * cosA;
			h.x = r.x;
			h.y = r.y;
			h.cutout = r.cutout;
			h.zoomed = r.zoomed;
			anyZoom = anyZoom || r.zoomed;
			hits.push_back(h);
		}
		f.total = static_cast<std::uint32_t>(hits.size());
		if (f.total < kProbeRays / 2) {
			f.status = Status::kTooFew;
			return f;
		}
		std::vector<double> ts;
		for (const auto& h : hits)
			if (!h.open)
				ts.push_back(h.t);
		const double thr = LayerThreshold(ts);
		// The occluder's depth from every pass's near hits; the opening (open set, area, moments) from the zoomed pass when there is one
		// (its rays cover the zoom disc of radius zoom.s), else from all rays (each pass covers the whole cone once).
		std::vector<double> nearAxial;
		std::vector<const Hit*> farHits;
		std::uint32_t areaRays = 0, ring = 0, ringOpen = 0;
		for (const auto& h : hits) {
			const bool isFar = h.open || h.t > thr;
			if (!isFar)
				nearAxial.push_back(h.axial);
			if (anyZoom && !h.zoomed)
				continue;
			++areaRays;
			if (isFar)
				farHits.push_back(&h);
			if (!anyZoom && std::sqrt(h.x * h.x + h.y * h.y) > 0.85) {
				++ring;
				ringOpen += isFar ? 1u : 0u;
			}
		}
		if (anyZoom) {
			// The zoom's outer ring: open rays there mean the zoom (and so the area) cut the opening short.
			for (const auto& h : hits) {
				if (!h.zoomed)
					continue;
				const double dx = h.x - a_in.zoom.cx, dy = h.y - a_in.zoom.cy;
				if (std::sqrt(dx * dx + dy * dy) > 0.85 * a_in.zoom.s) {
					++ring;
					ringOpen += (h.open || h.t > thr) ? 1u : 0u;
				}
			}
		}
		f.nearCount = static_cast<std::uint32_t>(nearAxial.size());
		f.farCount = static_cast<std::uint32_t>(farHits.size());
		f.edgeShare = ring ? static_cast<double>(ringOpen) / ring : 0.0;
		const bool layered = thr < 1e29 && f.nearCount >= 3;
		if (!layered) {
			// One layer: the whole cone reaches the room (deep hits) or nothing gets in (shallow hits at the occluder).
			std::vector<double> ax;
			for (const auto& h : hits)
				ax.push_back(h.open ? 1e30 : h.axial);
			std::nth_element(ax.begin(), ax.begin() + ax.size() / 2, ax.end());
			const double median = ax[ax.size() / 2];
			const bool deep = median > a_in.hTop + 0.25 * std::max(a_in.hBottom - a_in.hTop, 1.0);
			if (!deep) {
				f.status = Status::kBlocked;
				return f;
			}
			if (a_in.hTop <= 1.0) {
				f.status = Status::kUnknown;
				return f;
			}
			f.status = Status::kConeOpen;
			f.h = a_in.hTop;
			f.area = 3.14159265358979324 * (a_in.tanW * f.h) * (a_in.tanW * f.h);
			f.rEq = std::sqrt(f.area / 3.14159265358979324);
			f.a = f.b = f.rEq;
			f.farCount = f.total;
			std::uint32_t cut = 0;
			for (const auto& h : hits)
				cut += h.cutout ? 1u : 0u;
			f.cutoutShare = static_cast<double>(cut) / f.total;
			f.masked = f.cutoutShare >= kCutoutShare;
			return f;
		}
		if (f.farCount < 3 || f.farCount * 50u < areaRays) {
			f.status = Status::kBlocked;
			return f;
		}
		std::nth_element(nearAxial.begin(), nearAxial.begin() + nearAxial.size() / 2, nearAxial.end());
		f.h = nearAxial[nearAxial.size() / 2];
		const double s = a_in.tanW * f.h;
		double sx = 0.0, sy = 0.0;
		std::uint32_t cut = 0;
		for (const Hit* h : farHits) {
			sx += h->x * s;
			sy += h->y * s;
			cut += h->cutout ? 1u : 0u;
		}
		const double n = static_cast<double>(f.farCount);
		f.mx = sx / n;
		f.my = sy / n;
		double cxx = 0.0, cyy = 0.0, cxy = 0.0;
		for (const Hit* h : farHits) {
			const double dx = h->x * s - f.mx, dy = h->y * s - f.my;
			cxx += dx * dx;
			cyy += dy * dy;
			cxy += dx * dy;
		}
		cxx /= n;
		cyy /= n;
		cxy /= n;
		const double tr = 0.5 * (cxx + cyy);
		const double det = std::sqrt(std::max(0.25 * (cxx - cyy) * (cxx - cyy) + cxy * cxy, 0.0));
		const double l1 = std::max(tr + det, 0.0), l2 = std::max(tr - det, 0.0);
		f.angle = 0.5 * std::atan2(2.0 * cxy, cxx - cyy);
		const double regionArea = 3.14159265358979324 * (anyZoom ? a_in.zoom.s * a_in.zoom.s : 1.0);
		f.area = n / static_cast<double>(areaRays) * regionArea * s * s;
		f.rEq = std::sqrt(f.area / 3.14159265358979324);
		// A uniform ellipse: variance = semi-axis^2 / 4. A few rays (a small opening) say little about the shape: the moments of n points
		// on a lattice of spacing g underestimate the extent by about g / 2 in every direction (each point stands for a g x g cell).
		const double cell = std::sqrt(regionArea / static_cast<double>(areaRays)) * s;
		const double ma = 2.0 * std::sqrt(l1 + cell * cell / 12.0), mb = 2.0 * std::sqrt(l2 + cell * cell / 12.0);
		const double momentArea = 3.14159265358979324 * ma * mb;
		f.fill = momentArea > 1e-6 ? std::min(f.area / momentArea, 1.0) : 1.0;
		const double k = momentArea > 1e-6 ? std::sqrt(f.area / momentArea) : 0.0;
		f.a = momentArea > 1e-6 ? ma * k : f.rEq;
		f.b = momentArea > 1e-6 ? mb * k : f.rEq;
		f.cutoutShare = static_cast<double>(cut) / n;
		f.masked = f.cutoutShare >= kCutoutShare;
		f.patterned = f.farCount >= 8 && f.fill < kPatternFill;
		f.status = Status::kFitted;
		return f;
	}

	/// The cone's tan seen from receiver P (TracePointLightsCS OpeningTan: same expression): the equal-solid-angle cone of the opening
	/// (centre c, unit normal n toward the room, equivalent radius rEq), at least a_tanMin, at most kTanMax.
	inline double PixelTan(const double a_c[3], const double a_n[3], double a_rEq, const double a_p[3], double a_tanMin)
	{
		const double d[3] = { a_p[0] - a_c[0], a_p[1] - a_c[1], a_p[2] - a_c[2] };
		const double r = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
		const double cg = (a_n[0] * d[0] + a_n[1] * d[1] + a_n[2] * d[2]) / std::max(r, 1e-3);
		const double t = cg > 0.0 ? a_rEq * std::sqrt(cg) / std::max(r, 1.0) : 0.0;
		return std::min(std::max(a_tanMin, t), kTanMax);
	}

	/// One 64-byte record of the point trace's source buffer (RayTracingPointLights::GpuSource / TracePointLightsCS PLSource layout).
	struct Record
	{
		float posRadius[4];
		float atten[4];
		float spot[4];
		std::uint32_t info[4];
	};
	static_assert(sizeof(Record) == 64);

	/// A window beam of this frame (world axes).
	struct BeamDesc
	{
		const void* key = nullptr;  // the engine light (identity only)
		double pos[3]{};
		double dir[3]{};            // spot direction, light to surface (unit)
		double tanW = 0.0;          // the cone's tan
		double radius = 0.0;        // the light's reach (rays stop there)
	};

	struct Box
	{
		double lo[3]{}, hi[3]{};
	};

	inline bool SlabHit(const Box& a_box, const double a_o[3], const double a_d[3], double& o_t0, double& o_t1)
	{
		o_t0 = 0.0;
		o_t1 = 1e30;
		for (int a = 0; a < 3; ++a) {
			if (std::abs(a_d[a]) < 1e-9) {
				if (a_o[a] < a_box.lo[a] || a_o[a] > a_box.hi[a])
					return false;
				continue;
			}
			double ta = (a_box.lo[a] - a_o[a]) / a_d[a], tb = (a_box.hi[a] - a_o[a]) / a_d[a];
			if (ta > tb)
				std::swap(ta, tb);
			o_t0 = std::max(o_t0, ta);
			o_t1 = std::min(o_t1, tb);
		}
		return o_t0 < o_t1;
	}

	/// The per-beam fits of the current interior: probes sent two at a time (two passes per beam), answers matched by token, fits kept until
	/// the scene changes or the beam moves. Pure std (the harness drives it like RayTracing does).
	class Tracker
	{
	public:
		struct Entry
		{
			BeamDesc beam;
			std::uint32_t pass = 0;       // the next pass to send (kPasses = done)
			std::uint32_t token = 0;      // in flight (0 = none)
			std::uint32_t sentFrame = 0;
			std::uint32_t tries = 0;
			Region region;                // the region of the pass in flight / pass 1's
			double tNorm = 1.0;
			std::vector<ProbeRay> rays;
			Fit fit;
			double centre[3]{};           // world
			bool done = false;
			std::uint32_t doneFrame = 0;
		};

		static constexpr std::uint32_t kResendFrames = 30;  // no answer after this many frames: send again
		static constexpr std::uint32_t kMaxTries = 4;       // per pass; then the beam keeps the slider (kTooFew)
		static constexpr double kRampFrames = 45.0;         // the fit fades in over this many frames

		void Clear()
		{
			entries_.clear();
			sceneKey_ = 0;
		}

		/// A new scene (interior cell / transition epoch / capture state): every fit goes.
		void SetScene(std::uint64_t a_key)
		{
			if (a_key != sceneKey_) {
				entries_.clear();
				sceneKey_ = a_key;
			}
		}

		/// The counter words kWordBase .. (kProbeSlots x kWordsPerProbe) of a read-back.
		void Feed(const std::uint32_t* a_words, std::uint32_t a_frame)
		{
			for (std::uint32_t j = 0; j < kProbeSlots; ++j) {
				const std::uint32_t* w = a_words + j * kWordsPerProbe;
				if (w[0] == 0)
					continue;
				for (auto& e : entries_) {
					if (e.token == 0 || e.token != w[0])
						continue;
					Unpack(w, e.token, e.pass, e.region, e.rays);
					e.token = 0;
					e.tries = 0;
					if (e.pass == 0) {
						e.region = ZoomFrom(e.rays, e.tNorm);
						e.pass = 1;
					} else {
						e.pass = kPasses;
						Finish(e, a_frame);
					}
					break;
				}
			}
		}

		/// This frame's beams: entries made / checked, up to kProbeSlots probes written (o_probes, zero = none; camera-relative).
		void Frame(const std::vector<BeamDesc>& a_beams, const Box& a_box, const double a_camera[3], std::uint32_t a_frame, Record o_probes[kProbeSlots])
		{
			box_ = a_box;
			for (std::uint32_t j = 0; j < kProbeSlots; ++j)
				o_probes[j] = Record{};
			for (const auto& b : a_beams) {
				Entry* e = FindMut(b.key);
				if (e && !Same(e->beam, b)) {
					*e = Entry{};
					e->beam = b;
					Start(*e);
				} else if (!e) {
					entries_.push_back(Entry{});
					entries_.back().beam = b;
					Start(entries_.back());
				}
			}
			std::uint32_t sent = 0;
			for (auto& e : entries_) {
				if (sent >= kProbeSlots)
					break;
				if (e.done || e.pass >= kPasses)
					continue;
				bool live = false;
				for (const auto& b : a_beams)
					live = live || b.key == e.beam.key;
				if (!live)
					continue;
				if (e.token != 0 && a_frame - e.sentFrame < kResendFrames)
					continue;
				if (e.token != 0 && ++e.tries >= kMaxTries) {
					e.token = 0;
					e.fit = Fit{};
					e.fit.status = Status::kTooFew;
					e.done = true;
					e.doneFrame = a_frame;
					continue;
				}
				e.token = NextToken();
				e.sentFrame = a_frame;
				Record& r = o_probes[sent++];
				for (int k = 0; k < 3; ++k)
					r.posRadius[k] = static_cast<float>(e.beam.pos[k] - a_camera[k]);
				r.posRadius[3] = static_cast<float>(e.tNorm);
				for (int k = 0; k < 3; ++k)
					r.atten[k] = static_cast<float>(e.beam.dir[k]);
				r.atten[3] = static_cast<float>(e.beam.tanW);
				const Region region = e.pass == 1 ? e.region : Region{};
				r.spot[0] = static_cast<float>(region.cx);
				r.spot[1] = static_cast<float>(region.cy);
				r.spot[2] = static_cast<float>(region.s);
				r.spot[3] = static_cast<float>(e.pass);
				r.info[0] = e.token;
				const float radius = static_cast<float>(e.beam.radius);
				std::memcpy(&r.info[1], &radius, sizeof(float));
				if (e.pass == 0)
					e.region = Region{};
			}
		}

		/// The opening record of a beam (camera-relative), false = no soft opening (the slider). The equivalent radius ramps in over kRampFrames
		/// after the fit (from the slider's softness: no jump when the fit lands a few frames after the beam first shows).
		bool OpeningRecord(const void* a_key, const double a_camera[3], std::uint32_t a_frame, Record& o_record) const
		{
			const Entry* e = Find(a_key);
			if (!e || !e->done || !e->fit.Soft())
				return false;
			o_record = Record{};
			for (int k = 0; k < 3; ++k)
				o_record.posRadius[k] = static_cast<float>(e->centre[k] - a_camera[k]);
			const double ramp = std::clamp(static_cast<double>(a_frame - e->doneFrame) / kRampFrames, 0.0, 1.0);
			o_record.posRadius[3] = static_cast<float>(e->fit.rEq * ramp);
			for (int k = 0; k < 3; ++k)
				o_record.atten[k] = static_cast<float>(e->beam.dir[k]);
			o_record.atten[3] = 0.0f;
			return true;
		}

		const Entry* Find(const void* a_key) const
		{
			for (const auto& e : entries_)
				if (e.beam.key == a_key)
					return &e;
			return nullptr;
		}
		const std::vector<Entry>& Entries() const { return entries_; }

	private:
		static bool Same(const BeamDesc& a, const BeamDesc& b)
		{
			for (int k = 0; k < 3; ++k)
				if (std::abs(a.pos[k] - b.pos[k]) > 1.0 || std::abs(a.dir[k] - b.dir[k]) > 1e-3)
					return false;
			return std::abs(a.tanW - b.tanW) <= 1e-3 * std::max(a.tanW, 1e-3) && std::abs(a.radius - b.radius) <= 1.0;
		}
		Entry* FindMut(const void* a_key)
		{
			for (auto& e : entries_)
				if (e.beam.key == a_key)
					return &e;
			return nullptr;
		}
		std::uint32_t NextToken()
		{
			nextToken_ = (nextToken_ + 1u) & 0x3FFFFFFFu;
			if (nextToken_ == 0u)
				nextToken_ = 1u;
			return nextToken_;
		}
		void Start(Entry& a_e) const
		{
			// tNorm: the farthest corner of the box from the light (the deepest hit), at most the light's reach.
			double t = 0.0;
			for (int k = 0; k < 8; ++k) {
				const double c[3] = { (k & 1) ? box_.hi[0] : box_.lo[0], (k & 2) ? box_.hi[1] : box_.lo[1], (k & 4) ? box_.hi[2] : box_.lo[2] };
				const double d[3] = { c[0] - a_e.beam.pos[0], c[1] - a_e.beam.pos[1], c[2] - a_e.beam.pos[2] };
				t = std::max(t, std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]));
			}
			a_e.tNorm = std::max(std::min(t + 32.0, std::max(a_e.beam.radius, 1.0)), 1.0);
		}
		void Finish(Entry& a_e, std::uint32_t a_frame) const
		{
			FitInput in;
			in.tanW = a_e.beam.tanW;
			in.tNorm = a_e.tNorm;
			in.zoom = a_e.region;
			double t0 = 0.0, t1 = 0.0;
			if (SlabHit(box_, a_e.beam.pos, a_e.beam.dir, t0, t1)) {
				in.hTop = t0;
				in.hBottom = t1;
			}
			in.rays = std::move(a_e.rays);
			a_e.rays.clear();
			a_e.fit = FitOpening(in);
			double T[3], B[3];
			Basis(a_e.beam.dir, T, B);
			for (int k = 0; k < 3; ++k)
				a_e.centre[k] = a_e.beam.pos[k] + a_e.beam.dir[k] * a_e.fit.h + T[k] * a_e.fit.mx + B[k] * a_e.fit.my;
			a_e.done = true;
			a_e.doneFrame = a_frame;
		}

		std::vector<Entry> entries_;
		std::uint64_t sceneKey_ = 0;
		std::uint32_t nextToken_ = 0;
		Box box_;
	};
}
