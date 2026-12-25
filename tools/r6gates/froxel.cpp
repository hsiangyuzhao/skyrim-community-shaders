// froxel: do the fog and the water keep the shadows of every light, and how much do they shimmer? (55c)
//
//   froxel <lamps.bin> <frames> <old dir> <new dir> <reference dir> [<reference dir> ...]
//     lamps.bin       the replay's R6D_LAMPS: every light of the frame, its slot in the recorded table and its slot / group record in the new one
//     old, new        the replay's R6D_FROXEL of the rule off / on (fog.bin, vis-<j>, id-<j>, own-<j>, surface-<j>, their .json)
//     reference dirs  the same with the reference kernels, pass 0, 1, ...: the 4 strongest lights of a place, the next 4, ... (each with its own ray)
// A light's share at a place is its unshadowed light there (attenuation x cone, on water x the angle to the water), worked out here. Shown = what the fog's
// (RTFogVisibility.hlsli) and the water's (WaterOwnLights.hlsli) reader makes of the bytes; a light the reader finds nothing for shines unshadowed.
// Truth = the reference's own ray per light, averaged over the frames (fog: the points move inside their cells; water: every frame alike).
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace
{
	struct Constants  // Backend.h FogTraceConstants
	{
		float inv[16], toSun[4];
		std::uint32_t grid[4];
		float z[4], camera[4], rect[4], lights[4], bounds[4], size[4];
	};
	struct Lamp
	{
		float pos[3], radius, atten[3], intensity, spot[4];
		std::uint32_t info[4];
		std::int32_t oldSlot, newSlot, group, serial;
	};
	static_assert(sizeof(Constants) == 192 && sizeof(Lamp) == 80);
	constexpr std::uint32_t kISL = 1u, kSpot = 8u, kBeam = 16u, kAim = 64u, kRoomBox = 256u;  // PointLights.h kSource*
	using Bytes = std::vector<std::uint8_t>;
	Bytes Read(const std::filesystem::path& a_path)
	{
		std::ifstream in(a_path, std::ios::binary);
		return Bytes(std::istreambuf_iterator<char>(in), {});
	}
	std::size_t RowBytes(const std::filesystem::path& a_json)
	{
		const auto b = Read(a_json);
		const std::string s(b.begin(), b.end());
		const auto k = s.find("\"rowBytes\":");
		return k == std::string::npos ? 0 : std::strtoull(s.c_str() + k + 11, nullptr, 10);
	}
	float Half(std::uint32_t h)
	{
		const int e = (h >> 10) & 31;
		const float m = static_cast<float>(h & 1023) / 1024.0f, s = (h & 0x8000) ? -1.0f : 1.0f;
		return e == 0 ? s * std::ldexp(m, -14) : (e == 31 ? s * 1e30f : s * std::ldexp(1.0f + m, e - 15));
	}
	/// The light it gives at P.
	double Share(const Lamp& l, const double* P, bool a_water)
	{
		if (!(l.radius > 0.0f) || !(l.intensity > 0.0f))
			return 0.0;
		if (l.info[0] & kRoomBox) {
			std::uint32_t b[3];
			std::memcpy(b, l.spot, 12);
			if (P[0] < Half(b[0] & 0xFFFF) || P[1] < Half(b[0] >> 16) || P[2] < Half(b[1] & 0xFFFF) || P[0] > Half(b[1] >> 16) || P[1] > Half(b[2] & 0xFFFF) || P[2] > Half(b[2] >> 16))
				return 0.0;
		}
		const double v[3] = { P[0] - l.pos[0], P[1] - l.pos[1], P[2] - l.pos[2] };
		const double d = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
		if (d >= l.radius)
			return 0.0;
		double a = 1.0;
		if (!(l.info[0] & kBeam)) {
			if (l.info[0] & kISL) {
				const double t = std::clamp((l.radius - d) * l.atten[1], 0.0, 1.0);
				a = 0.8 * 70.0 * 70.0 / (d * d + l.atten[2]) * t * t * (3.0 - 2.0 * t);
			} else
				a = 1.0 - d * l.atten[0] * d * l.atten[0];
		}
		if (l.info[0] & kSpot) {
			const double c = d > 1e-3 ? (v[0] * l.spot[0] + v[1] * l.spot[1] + v[2] * l.spot[2]) / d : 0.0;
			if (c <= 1e-4)
				return 0.0;
			const double r = std::sqrt(std::clamp(1.0 - c * c, 0.0, 1.0)) / c / std::max(l.spot[3], 1e-4f);
			float fall;
			std::memcpy(&fall, &l.info[2], 4);
			if (r >= 1.0)
				return 0.0;
			a *= std::clamp(1.0 - std::pow(std::max(r, 1e-6), std::max(static_cast<double>(fall), 0.01)), 0.0, 1.0);
		}
		if (a_water) {
			const float* t = (l.info[0] & kAim) ? l.spot : l.pos;
			const double w[3] = { t[0] - P[0], t[1] - P[1], t[2] - P[2] };
			a *= std::max(w[2] / std::max(std::sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]), 1e-3), 0.0);
		}
		return a * l.intensity;
	}
	/// R6Producer.h FroxelLightId.
	std::uint32_t Number(const Lamp& l, bool a_new)
	{
		if (!a_new)
			return static_cast<std::uint32_t>(l.oldSlot + 1);
		if (l.newSlot >= 0)
			return static_cast<std::uint32_t>(l.newSlot + 1);
		return l.group < 0 ? 0u : (l.group < 62 ? 65u + static_cast<std::uint32_t>(l.group) : std::min(66u + static_cast<std::uint32_t>(l.group), 255u));
	}
	struct Run
	{
		std::vector<Bytes> vis, id, own;
		std::size_t visRow = 0, idRow = 0, ownRow = 0;
		void Load(const std::filesystem::path& a_dir, int a_frames, bool a_water)
		{
			visRow = RowBytes(a_dir / "vis.json");
			idRow = RowBytes(a_dir / "id.json");
			ownRow = RowBytes(a_dir / "own.json");
			for (int j = 0; j < a_frames; ++j) {
				const std::string n = "-" + std::to_string(j) + ".bin";
				if (a_water)
					own.push_back(Read(a_dir / ("own" + n)));
				else {
					vis.push_back(Read(a_dir / ("vis" + n)));
					id.push_back(Read(a_dir / ("id" + n)));
				}
			}
		}
		/// The bytes at a texel, and what the reader makes of them for light number a_id: -1 nothing.
		struct Four
		{
			std::uint32_t id[4];
			float v[4];
		};
		[[nodiscard]] Four At(int a_frame, std::size_t x, std::size_t y, bool a_water) const
		{
			Four f{};
			for (int k = 0; k < 4; ++k) {
				if (a_water) {
					std::uint16_t o;
					std::memcpy(&o, own[a_frame].data() + y * ownRow + x * 8 + k * 2, 2);
					const bool table = (o & 0x7Fu) != 0;
					f.id[k] = table ? o & 0x7Fu : o >> 8;
					f.v[k] = table ? static_cast<float>(o >> 7) / 511.0f : static_cast<float>((o >> 7) & 1u);
				} else {
					f.id[k] = id[a_frame][y * idRow + x * 4 + k];
					f.v[k] = static_cast<float>(vis[a_frame][y * visRow + x * 4 + k]) / 255.0f;
				}
			}
			return f;
		}
		static float Find(const Four& f, std::uint32_t a_id, bool a_water)
		{
			float rest = -1.0f;
			for (int k = 0; k < 4 && a_id != 0; ++k) {
				if (f.id[k] == a_id)
					return f.v[k];
				if (f.id[k] == 127u && !a_water)
					rest = f.v[k];
			}
			return rest;
		}
	};
	struct Sum
	{
		double C = 0, bare = 0, err = 0, over = 0, under = 0, shimmer = 0, truthShimmer = 0;
	};
}

int main(int argc, char** argv)
{
	if (argc < 6)
		return 2;
	const auto raw = Read(argv[1]);
	std::vector<Lamp> lamps(raw.size() / sizeof(Lamp));
	std::memcpy(lamps.data(), raw.data(), lamps.size() * sizeof(Lamp));
	const int frames = std::atoi(argv[2]);
	const std::filesystem::path oldDir = argv[3], newDir = argv[4];
	const auto input = Read(newDir / "fog.bin");
	if (input.size() < 204 + sizeof(Constants) || lamps.empty())
		return 2;
	int result = 0;
	for (const bool water : { false, true }) {
		if (!std::filesystem::exists(newDir / (water ? "own-0.bin" : "vis-0.bin")))
			continue;
		Constants c;
		std::memcpy(&c, input.data() + (water ? 204 : 0), sizeof(c));
		Run arm[2];
		arm[0].Load(oldDir, frames, water);
		arm[1].Load(newDir, frames, water);
		std::vector<Run> ref(static_cast<std::size_t>(argc - 5));
		for (int p = 5; p < argc; ++p)
			ref[p - 5].Load(argv[p], frames, water);
		const auto surface = water ? Read(newDir / "surface-0.bin") : Bytes{};
		const std::size_t surfaceRow = RowBytes(newDir / "surface.json");
		const std::uint32_t gx = (c.grid[0] + 1) / 2, gy = (c.grid[1] + 1) / 2;
		const std::uint32_t W = water ? static_cast<std::uint32_t>(c.size[0]) : gx, H = water ? static_cast<std::uint32_t>(c.size[1]) : gy, D = water ? 1u : c.grid[2];
		const std::uint32_t step = water ? 6u : 2u;
		Sum sum[2][3];  // arm; all lights, beams, the fourth strongest of a place
		double unknown = 0, all = 0;
		std::size_t places = 0;
		std::vector<double> C(lamps.size());
		std::vector<std::size_t> order;
		for (std::uint32_t z = 0; z < D; ++z)
			for (std::uint32_t y = 0; y < H; y += step)
				for (std::uint32_t x = 0; x < W; x += step) {
					double P[3];
					{
						double n[4] = { 0, 0, 0, 1 };
						if (water) {
							std::uint32_t s;
							std::memcpy(&s, surface.data() + y * surfaceRow + x * 4ull, 4);
							if (s == 0xFFFFFFFFu)
								continue;
							n[0] = (x + 0.5) * c.size[2] * 2 - 1;
							n[1] = 1 - (y + 0.5) * c.size[3] * 2;
						} else {
							const double u = std::min((x * 2.0 + 1.0) / c.grid[0], 1.0), v = std::min((y * 2.0 + 1.0) / c.grid[1], 1.0);
							const double e = std::exp2(std::min((z + 0.5) / std::max(c.z[2], 1e-4f), 120.0)), vd = (e - c.z[1]) / std::max(c.z[0], 1e-20f);
							n[0] = u * 2 - 1;
							n[1] = 1 - v * 2;
							n[2] = (c.camera[0] - c.camera[2] / std::max(vd, 1e-3)) / c.camera[1];
						}
						double q[4]{};
						for (int r = 0; r < 4; ++r)
							for (int k = 0; k < 4; ++k)
								q[r] += static_cast<double>(c.inv[r * 4 + k]) * n[k];
						for (int k = 0; k < 3; ++k)
							P[k] = q[k] / q[3];
						if (water) {
							float dist;
							std::memcpy(&dist, surface.data() + y * surfaceRow + x * 4ull, 4);
							const double l = std::sqrt(P[0] * P[0] + P[1] * P[1] + P[2] * P[2]);
							for (double& k : P)
								k *= dist / std::max(l, 1e-6);
						}
					}
					const std::size_t ty = water ? y : y + static_cast<std::size_t>(gy) * z;
					const auto probe = ref[0].At(0, x, ty, water);
					if (probe.id[0] == 0)
						continue;  // behind the surface, or no light
					order.clear();
					double total = 0;
					for (std::size_t j = 0; j < lamps.size(); ++j) {
						C[j] = Share(lamps[j], P, water);
						if (C[j] > 1e-4) {
							order.push_back(j);
							total += C[j];
						}
					}
					if (order.empty())
						continue;
					std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return C[a] > C[b]; });
					++places;
					std::vector<std::vector<Run::Four>> r(ref.size()), a[2];
					for (std::size_t p = 0; p < ref.size(); ++p)
						for (int f = 0; f < frames; ++f)
							r[p].push_back(ref[p].At(f, x, ty, water));
					for (int s = 0; s < 2; ++s) {
						a[s].resize(1);
						for (int f = 0; f < frames; ++f)
							a[s][0].push_back(arm[s].At(f, x, ty, water));
					}
					// Per class: the frames' shown and true light.
					std::vector<double> shown[2][3], truth[3];
					double known[3]{};
					for (int k = 0; k < 3; ++k) {
						truth[k].assign(frames, 0.0);
						for (int s = 0; s < 2; ++s)
							shown[s][k].assign(frames, 0.0);
					}
					for (std::size_t rank = 0; rank < order.size(); ++rank) {
						const Lamp& L = lamps[order[rank]];
						const double w = C[order[rank]];
						all += w;
						const auto mine = Number(L, true);
						std::size_t p = 0;
						while (p < ref.size() && Run::Find(r[p][0], mine, true) < 0.0f)
							++p;
						if (p == ref.size()) {
							unknown += w;
							continue;
						}
						const bool in[3] = { true, (L.info[0] & kBeam) != 0, rank == 3 };
						for (int s = 0; s < 2; ++s) {
							const auto n = Number(L, s == 1);
							for (int f = 0; f < frames; ++f) {
								const float v = Run::Find(a[s][0][f], n, water);
								for (int k = 0; k < 3; ++k)
									if (in[k]) {
										shown[s][k][f] += w * (v < 0 ? 1.0 : v);
										sum[s][k].bare += v < 0 ? w / frames : 0.0;
									}
							}
						}
						for (int k = 0; k < 3; ++k)
							if (in[k]) {
								known[k] += w;
								for (int f = 0; f < frames; ++f)
									truth[k][f] += w * std::max(Run::Find(r[p][f], mine, true), 0.0f);
							}
					}
					const auto stat = [&](const std::vector<double>& v, double& o_mean) {
						o_mean = 0;
						for (const double q : v)
							o_mean += q / frames;
						double s = 0;
						for (const double q : v)
							s += (q - o_mean) * (q - o_mean);
						return std::sqrt(s / std::max(frames - 1, 1));
					};
					for (int k = 0; k < 3; ++k) {
						double t, m;
						const double ts = stat(truth[k], t);
						for (int s = 0; s < 2; ++s) {
							const double sd = stat(shown[s][k], m);
							auto& q = sum[s][k];
							q.C += known[k];
							q.err += std::abs(m - t);
							q.over += std::max(m - t, 0.0);
							q.under += std::max(t - m, 0.0);
							q.shimmer += sd;
							q.truthShimmer += ts;
						}
					}
				}
		std::printf("%s: %zu places, %zu lights; not in the reference %.3f%% of the light\n", water ? "water" : "fog", places, lamps.size(), 100 * unknown / std::max(all, 1e-9));
		const char* names[3] = { "all lights", "window beams", "4th strongest" };
		for (int k = 0; k < 3; ++k)
			for (int s = 0; s < 2; ++s) {
				const auto& q = sum[s][k];
				if (q.C > 0)
					std::printf("  %-13s rule %-3s | without an answer %7.3f%% | error to the truth %7.3f%% (too bright %7.3f%%, too dark %7.3f%%) | frame to frame %7.3f%% (one ray per light %7.3f%%)\n", names[k], s ? "on" : "off",
						100 * q.bare / q.C, 100 * q.err / q.C, 100 * q.over / q.C, 100 * q.under / q.C, 100 * q.shimmer / q.C, 100 * q.truthShimmer / q.C);
			}
		result |= sum[1][0].bare > sum[0][0].bare * 1.0001 ? 1 : 0;
	}
	return result;
}
