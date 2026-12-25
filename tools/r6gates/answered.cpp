// answered: does the point trace write an answer wherever a light of its lists shines? (55c)
//
// The trace's own outputs of one replayed frame against the lights it was given, with this file's own arithmetic (no code of the kernel's): a pixel
// that a round light plainly lights (inside 90 % of its range and its room box, facing it by more than 0.3) must have
//   - for a light of the group (it never has a slot): a sample of the shared estimate;
//   - for a light of the table: a sample of the shared estimate, or a slot.
// Pixels whose surface the trace could not tell (its NO ANSWER) are counted apart: the denoiser fills them.
//
//   answered <lights.bin> <stats dir> [name]
//     lights.bin  the replay's R6D_LIGHTS; stats dir  its --stats --stats-depth of ONE frame, without R6D_NORMAL (the lights are then weighed on the
//                 depth's normal, as here)
// Prints the share of tiles that only group lights reach. Exit 1: a lit pixel without an answer; 2: nothing to test.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace
{
	struct Source  // PointLights.h GpuSource
	{
		float pos[3], radius, atten[3], intensity, spot[4];
		std::uint32_t info[4];
	};
	static_assert(sizeof(Source) == 64);
	constexpr std::uint32_t kSpot = 8u, kBeam = 16u, kRoomBox = 256u;  // PointLights.h kSource*
	struct V3
	{
		double x, y, z;
	};
	V3 operator-(V3 a, V3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
	double Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
	V3 Cross(V3 a, V3 b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
	double Len(V3 a) { return std::sqrt(Dot(a, a)); }
	float Half(std::uint32_t h)
	{
		const int e = (h >> 10) & 31;
		const float m = static_cast<float>(h & 1023) / 1024.0f, s = (h & 0x8000) ? -1.0f : 1.0f;
		return e == 0 ? s * std::ldexp(m, -14) : (e == 31 ? s * 1e30f : s * std::ldexp(1.0f + m, e - 15));
	}
	template <class T>
	std::vector<T> Read(const std::filesystem::path& a_path)
	{
		std::ifstream in(a_path, std::ios::binary | std::ios::ate);
		std::vector<T> v(in ? static_cast<std::size_t>(in.tellg()) / sizeof(T) : 0);
		in.seekg(0);
		in.read(reinterpret_cast<char*>(v.data()), static_cast<std::streamsize>(v.size() * sizeof(T)));
		return v;
	}
}

int main(int argc, char** argv)
{
	if (argc < 3)
		return 2;
	const std::filesystem::path dir = argv[2];
	const char* name = argc > 3 ? argv[3] : "";
	const auto raw = Read<std::uint8_t>(argv[1]);
	if (raw.size() < 88) {
		std::printf("%s: no light list\n", name);
		return 2;
	}
	std::uint32_t counts[2];
	float m[16], size[4];
	std::memcpy(counts, raw.data(), 8);
	std::memcpy(m, raw.data() + 8, 64);
	std::memcpy(size, raw.data() + 72, 16);
	std::vector<Source> lights(counts[0] + counts[1]);
	if (raw.size() != 88 + lights.size() * 64) {
		std::printf("%s: the light list has %zu bytes for %zu lights\n", name, raw.size(), lights.size());
		return 2;
	}
	std::memcpy(lights.data(), raw.data() + 88, lights.size() * 64);
	const int W = static_cast<int>(size[0]), H = static_cast<int>(size[1]);
	const std::size_t n = static_cast<std::size_t>(W) * H;
	const auto depth = Read<float>(dir / "DepthMask.bin");
	const auto rem = Read<std::uint16_t>(dir / "PointRemainder.mean.f16");
	const auto ids = Read<std::uint8_t>(dir / "PointSources.ids.u8");
	const auto vis = Read<std::uint16_t>(dir / "PointVisibility.mean.f16");
	std::size_t pitch = 0;  // floats per row: the depth texture may be larger than the frame
	{
		const auto text = Read<char>(dir / "DepthMask.json");
		const std::string s(text.begin(), text.end());
		if (const auto k = s.find("\"rowBytes\":"); k != std::string::npos)
			pitch = std::strtoull(s.c_str() + k + 11, nullptr, 10) / 4;
	}
	if (n == 0 || pitch < static_cast<std::size_t>(W) || depth.size() < pitch * H || rem.size() != n * 2 || ids.size() != n * 4 || vis.size() != n * 4) {
		std::printf("%s: outputs of another size (%d x %d: depth %zu, estimate %zu, slots %zu)\n", name, W, H, depth.size(), rem.size(), ids.size());
		return 2;
	}
	const auto at = [&](int x, int y) {
		const double d = std::fabs(depth[static_cast<std::size_t>(y) * pitch + x]);
		const double c[4] = { (x + 0.5) * size[2] * 2.0 - 1.0, 1.0 - (y + 0.5) * size[3] * 2.0, d, 1.0 };
		double r[4]{};
		for (int i = 0; i < 4; ++i)
			for (int k = 0; k < 4; ++k)
				r[i] += static_cast<double>(m[i * 4 + k]) * c[k];
		return V3{ r[0] / r[3], r[1] / r[3], r[2] / r[3] };
	};
	std::size_t lit[2]{}, bare[2]{}, tiles = 0, groupOnly = 0, bareTiles = 0, sampled = 0, untold = 0;
	for (int ty = 0; ty < H; ty += 8)
		for (int tx = 0; tx < W; tx += 8) {
			bool any[2]{}, tileBare = false;
			for (int y = ty; y < std::min(ty + 8, H); ++y)
				for (int x = tx; x < std::min(tx + 8, W); ++x) {
					const std::size_t i = static_cast<std::size_t>(y) * W + x;
					const double d = std::fabs(depth[static_cast<std::size_t>(y) * pitch + x]);
					if (!(d > 0.0) || d >= 1.0 || x == 0 || y == 0 || x == W - 1 || y == H - 1)
						continue;
					const V3 P = at(x, y);
					const V3 l = at(x - 1, y), r = at(x + 1, y), u = at(x, y - 1), b = at(x, y + 1);
					const auto step = [&](int px, int py) { return std::fabs(std::fabs(depth[static_cast<std::size_t>(py) * pitch + px]) - d); };
					const V3 ex = step(x - 1, y) < step(x + 1, y) ? P - l : r - P, ey = step(x, y - 1) < step(x, y + 1) ? P - u : b - P;
					V3 N = Cross(ex, ey);
					const double len = Len(N);
					if (!(len > 0.0))
						continue;
					const double side = Dot(N, P) > 0.0 ? -1.0 / len : 1.0 / len;
					N = { N.x * side, N.y * side, N.z * side };
					const bool sample = rem[i * 2 + 1] != 0;
					const bool slot = (ids[i * 4] | ids[i * 4 + 1] | ids[i * 4 + 2] | ids[i * 4 + 3]) & 0x7Fu;
					sampled += sample;
					if (!sample && !slot && vis[i * 4] == 0) {  // NO ANSWER: an empty pixel has 1
						++untold;
						continue;
					}
					bool reach[2]{};
					for (std::size_t s = 0; s < lights.size(); ++s) {
						const Source& q = lights[s];
						const int which = s < counts[0] ? 0 : 1;
						if (!(q.radius > 0.0f) || !(q.intensity > 0.0f) || reach[which])
							continue;
						const V3 L = V3{ q.pos[0], q.pos[1], q.pos[2] } - P;
						const double dist = Len(L);
						if (dist >= q.radius)
							continue;
						any[which] = true;  // (nearly) the kernel's tile test
						if ((q.info[0] & (kSpot | kBeam)) || dist > 0.9 * q.radius || dist < 1.0 || Dot(N, L) < 0.3 * dist)
							continue;
						if (q.info[0] & kRoomBox) {
							std::uint32_t box[3];
							std::memcpy(box, q.spot, 12);
							if (P.x < Half(box[0] & 0xFFFF) || P.y < Half(box[0] >> 16) || P.z < Half(box[1] & 0xFFFF) || P.x > Half(box[1] >> 16) || P.y > Half(box[2] & 0xFFFF) || P.z > Half(box[2] >> 16))
								continue;
						}
						reach[which] = true;
					}
					if (reach[0]) {
						++lit[0];
						bare[0] += !sample && !slot;
					}
					if (reach[1]) {
						++lit[1];
						bare[1] += !sample;
						tileBare = tileBare || !sample;
					}
				}
			++tiles;
			groupOnly += any[1] && !any[0];
			bareTiles += tileBare;
		}
	std::printf("%s: %u in the group | tiles only group lights reach %.2f%% | lit by a group light %zu px, no sample %zu (%.4f%%), in %zu tiles | lit by a table light %zu px, no answer %zu (%.4f%%) | surface unknown %zu px | sampled %.1f%% of the frame\n", name, counts[1],
		100.0 * groupOnly / std::max<std::size_t>(tiles, 1), lit[1], bare[1], 100.0 * bare[1] / std::max<std::size_t>(lit[1], 1), bareTiles, lit[0], bare[0], 100.0 * bare[0] / std::max<std::size_t>(lit[0], 1), untold, 100.0 * sampled / n);
	if (lit[0] + lit[1] == 0)
		return 2;
	return bare[0] + bare[1] ? 1 : 0;
}
