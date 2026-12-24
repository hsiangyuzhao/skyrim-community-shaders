// The world surface records (WorldSurfaceLayout::BuildBlock): only faces within 60 degrees of each other make a curved surface, whatever the model's own
// normals say, and the character normals the same rule makes. cl /std:c++20 /EHsc /O2 /W4 /WX /I src\Features\RayTracing tools\world_surface_test\test.cpp
//   test.exe                      the checks
//   test.exe <backend\stream.bin...>  a hash of every character shape's normals (two trees must print the same), and the blocks' records and time
#include "CharacterVertexNormals.h"
#include "WorldSurfaceLayout.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#if __has_include("WorldSurfaceJobs.h")
#	define WITH_JOBS
#	include <condition_variable>
#	include "WorldSurfaceJobs.h"
// The pool, for the test: a thread per lane at the workers' priority, held back while g_hold is set.
std::atomic<bool> g_hold{ false }, g_noPool{ false }, g_poolThrows{ false };
std::atomic<int> g_live{ 0 }, g_started{ 0 }, g_polls{ 0 }, g_left{ 0 };  // g_left: lanes that ended at another priority than they began
namespace RayTracingRT::Jobs
{
	std::uint32_t WorkerCount() { return 3; }
	std::uint64_t Submit(std::uint64_t, std::function<void()> a_work)
	{
		if (g_poolThrows)
			throw std::bad_alloc();
		if (g_noPool)
			return 0;
		++g_live;
		++g_started;
		std::thread([w = std::move(a_work)] {
			SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
			while (g_hold)
				std::this_thread::yield();
			w();
			g_left += GetThreadPriority(GetCurrentThread()) != THREAD_PRIORITY_HIGHEST;
			--g_live;
		}).detach();
		return 1;
	}
	Status Poll(std::uint64_t)
	{
		++g_polls;
		return g_live > 0 ? Status::Pending : Status::Finished;
	}
}
// While a block is made: large allocations fail on demand, and the priority it is made at.
std::atomic<bool> g_fail{ false };
std::atomic<int> g_madeAt{ -100 };
const DWORD g_main = GetCurrentThreadId();
void* operator new(std::size_t a_size)
{
	if (a_size > 16384 && g_madeAt != -100 && GetCurrentThreadId() != g_main)
		g_madeAt = std::max(g_madeAt.load(), GetThreadPriority(GetCurrentThread()));
	if (a_size > 16384 && g_fail && GetCurrentThreadId() != g_main)
		throw std::bad_alloc();
	if (void* p = std::malloc(a_size ? a_size : 1))
		return p;
	throw std::bad_alloc();
}
void operator delete(void* a_p) noexcept { std::free(a_p); }
void operator delete(void* a_p, std::size_t) noexcept { std::free(a_p); }
#endif

namespace
{
	int g_failed = 0;
	void Check(bool a_ok, const char* a_what)
	{
		std::printf("%s %s\n", a_ok ? "ok  " : "FAIL", a_what);
		g_failed += a_ok ? 0 : 1;
	}

	struct Mesh
	{
		std::vector<float> p;
		std::vector<std::uint32_t> i, authored;  // authored: the model's own (smoothed) normals, which must not matter
	};
	/// The block; the tree before this contract took the model's own normals.
	template <class P, class I, class N>
	std::vector<std::uint32_t> Block(const P& a_p, const I& a_i, const N& a_n, WorldSurfaceLayout::BlockStats& o_stats)
	{
		if constexpr (requires { WorldSurfaceLayout::BuildBlock(a_p, a_i, a_n, &o_stats); })
			return WorldSurfaceLayout::BuildBlock(a_p, a_i, a_n, &o_stats);
		else
			return WorldSurfaceLayout::BuildBlock(a_p, a_i, &o_stats);
	}
	std::uint32_t Oct(double a_x, double a_y, double a_z)
	{
#if __has_include("OctNormalCpu.h")
		return OctNormalCpu::OctEncode(static_cast<float>(a_x), static_cast<float>(a_y), static_cast<float>(a_z));
#else
		return WorldSurfaceLayout::OctEncode(static_cast<float>(a_x), static_cast<float>(a_y), static_cast<float>(a_z));
#endif
	}
	void UnOct(std::uint32_t a_w, float o_n[3])
	{
#if __has_include("OctNormalCpu.h")
		OctNormalCpu::OctDecode(a_w, o_n);
#else
		WorldSurfaceLayout::OctDecode(a_w, o_n);
#endif
	}

	void TurnInside(Mesh& io_m)
	{
		for (std::size_t t = 0; t < io_m.i.size(); t += 3)
			std::swap(io_m.i[t + 1], io_m.i[t + 2]);
	}
	/// A beam: a box whose faces share its 8 vertices, with normals averaged over the corner. a_in: seen from inside (a room).
	Mesh Beam(float a_x, float a_y, float a_z, bool a_in)
	{
		Mesh m;
		for (int k = 0; k < 8; ++k) {
			const float s[3] = { k & 1 ? 1.0f : -1.0f, k & 2 ? 1.0f : -1.0f, k & 4 ? 1.0f : -1.0f };
			m.p.insert(m.p.end(), { s[0] * a_x, s[1] * a_y, s[2] * a_z });
			const double o = a_in ? -1.0 : 1.0;
			m.authored.push_back(Oct(o * s[0], o * s[1], o * s[2]));
		}
		static const std::uint32_t quads[6][4] = { { 0, 4, 6, 2 }, { 1, 3, 7, 5 }, { 0, 1, 5, 4 }, { 2, 6, 7, 3 }, { 0, 2, 3, 1 }, { 4, 5, 7, 6 } };
		for (const auto& q : quads)
			for (const std::uint32_t t : { 0u, 1u, 2u, 0u, 2u, 3u })
				m.i.push_back(q[t]);
		if (a_in)
			TurnInside(m);
		return m;
	}
	/// A cylinder of a_n sides, its caps sharing the rim's vertices.
	Mesh Pot(int a_n, bool a_in)
	{
		Mesh m;
		const double o = a_in ? -1.0 : 1.0;
		for (int ring = 0; ring < 2; ++ring)
			for (int k = 0; k < a_n; ++k) {
				const double a = 6.283185307179586 * k / a_n;
				m.p.insert(m.p.end(), { static_cast<float>(20.0 * std::cos(a)), static_cast<float>(20.0 * std::sin(a)), ring ? 30.0f : 0.0f });
				m.authored.push_back(Oct(o * std::cos(a), o * std::sin(a), o * (ring ? 0.7 : -0.7)));
			}
		const auto n = static_cast<std::uint32_t>(a_n);
		for (std::uint32_t k = 0; k < n; ++k) {
			const std::uint32_t l = (k + 1) % n;
			m.i.insert(m.i.end(), { k, l, n + l, k, n + l, n + k });
		}
		for (std::uint32_t k = 1; k + 1 < n; ++k)
			m.i.insert(m.i.end(), { 0, k + 1, k, n, n + k, n + k + 1 });
		if (a_in)
			TurnInside(m);
		return m;
	}
	/// Three faces meeting at one point, turned 0, 50 and 100 degrees about z, the middle one first: a chipped corner. The outer two are 100 degrees apart.
	Mesh Chip()
	{
		Mesh m;
		for (const double deg : { 50.0, 0.0, 100.0 }) {
			const double a = deg * 0.017453292519943295, n[2] = { std::cos(a), std::sin(a) };
			const double away = deg == 0.0 ? -1.0 : 1.0;  // along the face, off the middle one (the middle: either way)
			const float s[2] = { static_cast<float>(-n[1] * away * 10.0), static_cast<float>(n[0] * away * 10.0) };
			m.p.insert(m.p.end(), { 0.0f, 0.0f, 0.0f, s[0], s[1], 0.0f, s[0], s[1], 10.0f });
			const auto first = static_cast<std::uint32_t>(m.authored.size());
			m.i.insert(m.i.end(), { first, first + (away > 0 ? 1u : 2u), first + (away > 0 ? 2u : 1u) });
			for (int k = 0; k < 3; ++k)
				m.authored.push_back(Oct(std::cos(0.8726646), std::sin(0.8726646), 0.0));
		}
		return m;
	}
	bool HasRecord(const std::vector<std::uint32_t>& a_block, std::uint32_t a_t) { return !a_block.empty() && ((a_block[4 + (a_t >> 5) * 2] >> (a_t & 31)) & 1u) != 0u; }
	/// Every record's face normal and corner normals are on the side the triangle is wound to.
	bool SidesRight(const Mesh& a_m, const std::vector<std::uint32_t>& a_block)
	{
		if (a_block.empty())
			return true;
		const std::uint32_t* rec = a_block.data() + static_cast<std::size_t>(a_block[2]) * 4;
		for (std::uint32_t t = 0; t < a_m.i.size() / 3; ++t) {
			if (!HasRecord(a_block, t))
				continue;
			const auto at = [&](std::uint32_t a_k) { return &a_m.p[static_cast<std::size_t>(a_m.i[static_cast<std::size_t>(t) * 3 + a_k]) * 3]; };
			const float *a = at(0), *b = at(1), *c = at(2);
			const float u[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] }, v[3] = { c[0] - a[0], c[1] - a[1], c[2] - a[2] };
			const float g[3] = { u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0] };
			for (int k = 0; k < 4; ++k) {
				float n[3];
				UnOct(rec[k], n);
				if (!(g[0] * n[0] + g[1] * n[1] + g[2] * n[2] > 0.0f))
					return false;
			}
			rec += WorldSurfaceLayout::kRecordBytes / 4;
		}
		return true;
	}

	/// Two quads along x meeting at an edge, turned a_deg from each other, the second a_wide wide (the first 10). Six corners of its own each.
	Mesh Bend(double a_deg, float a_wide = 10.0f, float a_gap = 0.0f)
	{
		const double a = a_deg * 0.017453292519943295;
		const float c = static_cast<float>(std::cos(a)) * a_wide, s = static_cast<float>(std::sin(a)) * a_wide;
		Mesh m;
		m.p = { 0, -10, 0, 30, -10, 0, 30, 0, 0, 0, 0, 0, a_gap, 0, 0, 30 + a_gap, 0, 0, 30 + a_gap, c, -s, a_gap, c, -s };
		m.i = { 0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7 };
		m.authored.assign(8, Oct(0, 0, 1));
		return m;
	}
	void Turn(Mesh& io_m, std::uint32_t a_seed)
	{
		double q[4];
		for (int k = 0; k < 4; ++k)
			q[k] = static_cast<double>((a_seed = a_seed * 1664525u + 1013904223u) >> 8) / 8388608.0 - 1.0;
		const double l = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
		for (double& v : q)
			v /= l;
		const double x = q[0], y = q[1], z = q[2], w = q[3];
		const double r[3][3] = { { 1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w) }, { 2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w) },
			{ 2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y) } };
		for (std::size_t v = 0; v < io_m.p.size(); v += 3) {
			const double p[3] = { io_m.p[v], io_m.p[v + 1], io_m.p[v + 2] };
			for (int k = 0; k < 3; ++k)
				io_m.p[v + k] = static_cast<float>(r[k][0] * p[0] + r[k][1] * p[1] + r[k][2] * p[2] + 37.0 * (k + 1));
		}
	}
	float FromHalf(std::uint32_t a_h)
	{
		const int e = static_cast<int>((a_h >> 10) & 31u);
		const float m = static_cast<float>(a_h & 1023u);
		const float v = e == 0 ? 0.0f : std::ldexp(1.0f + m / 1024.0f, e - 15);
		return (a_h & 0x8000u) ? -v : v;
	}
	/// Every record found as the shader finds it (mask, prefix), its heights those of its own corners over its own normals; o_sum: the records seen.
	bool HeightsRight(const Mesh& a_m, const std::vector<std::uint32_t>& a_block, std::uint32_t& o_seen)
	{
		o_seen = 0;
		for (std::uint32_t t = 0; t < a_m.i.size() / 3 && !a_block.empty(); ++t) {
			const std::uint32_t bits = a_block[4 + static_cast<std::size_t>(t >> 5) * 2], before = a_block[5 + static_cast<std::size_t>(t >> 5) * 2];
			if (!(bits >> (t & 31u) & 1u))
				continue;
			std::uint32_t at = before;
			for (std::uint32_t k = 0; k < (t & 31u); ++k)
				at += bits >> k & 1u;
			if (at != o_seen++)
				return false;
			const std::uint32_t* rec = a_block.data() + static_cast<std::size_t>(a_block[2]) * 4 + static_cast<std::size_t>(at) * 8;
			const int pairs[6][2] = { { 0, 1 }, { 0, 2 }, { 1, 0 }, { 1, 2 }, { 2, 0 }, { 2, 1 } };
			for (int h = 0; h < 6; ++h) {
				const float* p = &a_m.p[static_cast<std::size_t>(a_m.i[static_cast<std::size_t>(t) * 3 + pairs[h][0]]) * 3];
				const float* q = &a_m.p[static_cast<std::size_t>(a_m.i[static_cast<std::size_t>(t) * 3 + pairs[h][1]]) * 3];
				float n[3];
				UnOct(rec[pairs[h][0]], n);
				const float want = (q[0] - p[0]) * n[0] + (q[1] - p[1]) * n[1] + (q[2] - p[2]) * n[2];
				const float have = FromHalf(rec[4 + h / 2] >> (h % 2 * 16) & 0xFFFFu);
				if (std::abs(have - want) > 0.002f * std::max(1.0f, std::abs(want)))
					return false;
			}
		}
		return !a_block.empty() && o_seen == a_block[3];
	}

	struct Reader
	{
		const std::uint8_t* p;
		template <class T>
		T Pod()
		{
			T v;
			std::memcpy(&v, p, sizeof(T));
			p += sizeof(T);
			return v;
		}
		template <class T>
		std::vector<T> Vec()
		{
			std::vector<T> v(static_cast<std::size_t>(Pod<std::uint64_t>()));
			if (!v.empty())
				std::memcpy(v.data(), p, v.size() * sizeof(T));
			p += v.size() * sizeof(T);
			return v;
		}
	};
	std::uint64_t Fnv(const void* a_data, std::size_t a_size, std::uint64_t a_h)
	{
		const auto* b = static_cast<const std::uint8_t*>(a_data);
		for (std::size_t k = 0; k < a_size; ++k)
			a_h = (a_h ^ b[k]) * 1099511628211ull;
		return a_h;
	}
	struct SkinVertexBytes  // RayTracingRT::SkinVertex: the position first
	{
		float w[8];
	};

	void Stream(const std::string& a_path)
	{
		namespace V = RayTracingVertexNormals;
		std::ifstream in(a_path, std::ios::binary);
		in.seekg(12);
		std::vector<std::uint8_t> b;
		std::uint64_t hash = 14695981039346656037ull, blocks = hash, shapes = 0, blas = 0, triangles = 0, records = 0, words = 0;
		double ms = 0.0, worst = 0.0;
		std::uint16_t op;
		std::uint64_t size;
		while (in.read(reinterpret_cast<char*>(&op), 2) && in.read(reinterpret_cast<char*>(&size), 8)) {
			constexpr std::uint16_t kCreateBlas = 25, kCreateSkinShape = 37;  // BackendRecord.h RecOp
			if (op != kCreateBlas && op != kCreateSkinShape) {
				in.seekg(static_cast<std::streamoff>(size), std::ios::cur);
				continue;
			}
			b.resize(static_cast<std::size_t>(size));
			in.read(reinterpret_cast<char*>(b.data()), static_cast<std::streamsize>(size));
			Reader r{ b.data() };
			const auto tag = r.Pod<std::uint8_t>();
			if (tag == 0)
				continue;
			if (op == kCreateSkinShape) {
				const auto v = r.Vec<SkinVertexBytes>();
				const auto i = r.Vec<std::uint32_t>();
				if (v.empty() || i.empty())
					continue;
				const auto count = static_cast<std::uint32_t>(v.size());
				const V::Positions p{ v[0].w, std::size(v[0].w) };
				for (const auto rule : { V::Rule::Weld, V::Rule::Crease }) {
					const auto topo = V::MakeTopology(p, count, i, rule);
					const auto n = V::Build(topo, rule, p, count, i);
					hash = Fnv(topo.cluster.data(), topo.cluster.size() * 4, hash);
					hash = Fnv(&topo.clusters, 4, Fnv(&topo.splits, 4, hash));
					hash = Fnv(n.data(), n.size() * 4, hash);
				}
				++shapes;
				continue;
			}
			const auto p = r.Vec<float>();
			const auto i = r.Vec<std::uint32_t>();
			const bool opaque = r.Vec<std::uint32_t>().empty();
			(void)r.Vec<std::uint32_t>();
			r.p += 40;  // the vertex colours
			if (!opaque || tag < 2)
				continue;
			const auto n = tag == 2 ? r.Vec<std::uint32_t>() : std::vector<std::uint32_t>{};
			WorldSurfaceLayout::BlockStats st;
			const auto t0 = std::chrono::steady_clock::now();
			const auto block = Block(p, i, n, st);
			const double one = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
			ms += one;
			worst = std::max(worst, one);
			++blas;
			triangles += i.size() / 3;
			records += st.records;
			words += block.size();
			blocks = Fnv(block.data(), block.size() * 4, blocks);
		}
		std::printf("%s: %llu character shapes, normals %016llx | %llu opaque meshes, %llu triangles, %llu records (%.1f MB, %016llx), %.0f ms in all, the slowest %.1f ms\n", a_path.c_str(),
			static_cast<unsigned long long>(shapes), static_cast<unsigned long long>(hash), static_cast<unsigned long long>(blas), static_cast<unsigned long long>(triangles),
			static_cast<unsigned long long>(records), static_cast<double>(words) * 4.0 / 1048576.0, static_cast<unsigned long long>(blocks), ms, worst);
		std::fflush(stdout);
	}
}

int main(int a_argc, char** a_argv)
{
	for (int f = 1; f < a_argc; ++f)
		Stream(a_argv[f]);
	if (a_argc > 1)
		return 0;
	WorldSurfaceLayout::BlockStats st;
	const auto beam = Beam(40.0f, 4.0f, 4.0f, false);
	auto block = Block(beam.p, beam.i, beam.authored, st);
	Check(block.empty() && st.records == 0, "a beam's 90 degree edges stay hard though its faces share their vertices and the model smooths them");
	{
		const auto chip = Chip();
		block = Block(chip.p, chip.i, chip.authored, st);
		float worst = 1.0f;
		const std::uint32_t* rec = block.empty() ? nullptr : block.data() + static_cast<std::size_t>(block[2]) * 4;
		for (std::uint32_t t = 0; t < 3; ++t) {
			if (!HasRecord(block, t))
				continue;
			float face[3], n[3];
			UnOct(rec[3], face);
			UnOct(rec[0], n);
			if (t > 0)  // the middle one is flat: no record
				worst = std::min(worst, n[0] * face[0] + n[1] * face[1] + n[2] * face[2]);
			rec += WorldSurfaceLayout::kRecordBytes / 4;
		}
		Check(st.records == 2 && worst > 0.88f, "two faces 100 degrees apart stay apart though a third between them joins each (within 28 degrees of their own)");
	}
	const auto room = Beam(200.0f, 200.0f, 100.0f, true);
	block = Block(room.p, room.i, room.authored, st);
	Check(block.empty(), "a room's walls: no records");
	for (const int sides : { 8, 16, 32 }) {
		const auto pot = Pot(sides, false);
		block = Block(pot.p, pot.i, pot.authored, st);
		const auto sideTriangles = static_cast<std::uint32_t>(sides) * 2;
		bool side = true, caps = true;
		for (std::uint32_t t = 0; t < pot.i.size() / 3; ++t) {
			if (t < sideTriangles)
				side = side && HasRecord(block, t);
			else
				caps = caps && !HasRecord(block, t);
		}
		std::printf("a pot of %d sides:\n", sides);
		Check(side, "its side stays round");
		Check(caps, "its flat caps have no record though they share the rim's vertices");
		Check(SidesRight(pot, block), "the records face outwards");
		float n[3] = { 0.0f, 0.0f, 1.0f };
		if (HasRecord(block, 0))
			UnOct(block[static_cast<std::size_t>(block[2]) * 4], n);
		Check(std::abs(n[2]) < 0.01f, "the rim's normal is the side's own, not bent towards the cap");
	}
	const auto well = Pot(16, true);
	block = Block(well.p, well.i, well.authored, st);
	Check(SidesRight(well, block), "a round room's records face inwards (no outward test)");
	{
		// The threshold, its exact hit, the weights and the weld.
		const auto records = [&](const Mesh& a_m) {
			st = {};
			block = Block(a_m.p, a_m.i, a_m.authored, st);
			return st.records;
		};
		Check(records(Bend(3.0)) == 4, "an edge of 3 degrees lifts: over the flat limit, and by more than the least lift");
		Check(records(Bend(58.0)) == 4 && records(Bend(62.0)) == 0, "an edge of 58 degrees is round, one of 62 hard");
		const auto uneven = Bend(40.0, 30.0f);  // the second side three times as wide: the edge's normal leans to it
		(void)records(uneven);
		float n[3] = {}, f[3] = {};
		if (!block.empty()) {
			const std::uint32_t* rec = block.data() + static_cast<std::size_t>(block[2]) * 4;
			UnOct(rec[2], n);  // the first triangle's third corner: on the edge
			UnOct(rec[3], f);
		}
		const float lean = n[0] * f[0] + n[1] * f[1] + n[2] * f[2];
		Check(lean > 0.0f && lean < std::cos(0.0174533f * 22.0f), "the larger face weighs more in an edge's normal");
		Check(records(Bend(40.0, 10.0f, 0.002f)) == 4 && records(Bend(40.0, 10.0f, 0.03f)) == 0, "points 0.002 apart are one, 0.03 apart are two");
		Check(records(Bend(-40.0)) == 0 && st.noLift == 4, "a hollow edge lifts nothing: no records");
		auto broken = Bend(40.0);
		broken.i[5] = 8;
		Check(records(broken) == 0 && block.empty(), "an index past the vertices: no block");
		Mesh cone;  // 100 faces at one point
		for (int k = 0; k < 100; ++k) {
			const double a = k * 0.06283185307179587;
			cone.p.insert(cone.p.end(), { static_cast<float>(20 * std::cos(a)), static_cast<float>(20 * std::sin(a)), 0.0f });
		}
		cone.p.insert(cone.p.end(), { 0.0f, 0.0f, 8.0f });
		for (std::uint32_t k = 0; k < 100; ++k)
			cone.i.insert(cone.i.end(), { k, (k + 1) % 100, 100u });
		cone.authored.assign(101, Oct(0, 0, 1));
		(void)records(cone);
		if (!block.empty())
			UnOct(block[static_cast<std::size_t>(block[2]) * 4 + 2], n);
		Check(st.records == 100 && n[2] > 0.9999f, "a point of 100 faces has one normal, theirs together");
		std::uint32_t seen = 0;
		Check(HeightsRight(cone, block, seen) && seen == 100, "its heights are its corners' over its normals, and each record is where the shader looks for it");
		auto pot = Pot(32, false);
		Turn(pot, 7);
		(void)records(pot);
		Check(HeightsRight(pot, block, seen) && seen == 64, "likewise a pot's, whose caps have none");
	}
#if defined(WITH_JOBS)
	{
		// The blocks made beside the render thread.
		auto pot = Pot(32, false);
		const auto want = WorldSurfaceLayout::BuildBlock(pot.p, pot.i);
		struct Geometry
		{
			std::vector<float> positions;
			std::vector<std::uint32_t> indices;
		};
		const auto geometry = [&] { return std::make_shared<const Geometry>(Geometry{ pot.p, pot.i }); };
		const auto wait = [](const auto& a_job) {
			while (!a_job->done.load(std::memory_order_acquire))
				std::this_thread::yield();
		};
		using Queue = WorldSurfaceLayout::SurfaceQueue<Geometry>;
		std::vector<std::shared_ptr<Queue::Job>> jobs;
		bool same = true;
		{
			Queue q;
			q.SetInPlace(false);
			for (int k = 0; k < 500; ++k) {
				jobs.push_back(q.Add(geometry(), 1 + k % 3));
				q.Tidy();
			}
			for (const auto& j : jobs) {
				wait(j);
				same = same && j->words == want && j->stats.records == want[3] && !j->geometry;
			}
		}
		Check(same, "every block made beside it is the block made in place, and lets its geometry go");
		const auto idle = [] {
			while (g_live > 0)
				std::this_thread::yield();
		};
		idle();
		g_hold = true;
		std::weak_ptr<const Geometry> alive;
		{
			Queue q;
			q.SetInPlace(false);
			auto shared = geometry();
			alive = shared;
			auto job = q.Add(std::move(shared), 1);
			auto released = q.Add(geometry(), 1);
			Check(!job->done, "a block not made yet says so");
			Queue::Drop(released);
			g_hold = false;
			wait(job);
			wait(released);
			Check(job->words == want && released->words.empty(), "a released shape's block is not made");
			idle();
			g_hold = true;
			auto late = geometry();
			alive = late;
			(void)q.Add(std::move(late), 1);
		}  // the queue goes while its lane has not begun
		g_hold = false;
		idle();
		Check(alive.expired(), "a queue that goes takes what has not begun with it");
		{
			// A lane is given back whatever happens to its jobs: else no later block would ever be made and its shapes would never be shown.
			const auto done = [](const auto& a_job) {
				for (const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5); !a_job->done.load(std::memory_order_acquire);) {
					if (std::chrono::steady_clock::now() > end)
						return false;
					std::this_thread::yield();
				}
				return true;
			};
			Queue q;
			q.SetInPlace(false);
			bool all = true;
			for (int k = 0; k < 3000 && all; ++k) {
				const auto job = q.Add(geometry(), 1);
				all = done(job) && job->words == want;
				if (k % 3 == 0)
					idle();
			}
			Check(all, "3000 blocks one after another through one lane: every one is made");
			idle();
			g_fail = true;
			auto large = Pot(1024, false);
			const auto big = std::make_shared<const Geometry>(Geometry{ large.p, large.i });
			const auto starved = q.Add(big, 1);
			const bool ended = done(starved);
			idle();
			g_fail = false;
			const auto after = q.Add(geometry(), 1);
			Check(ended && starved->words.empty() && starved->stats.records == 0 && done(after) && after->words == want, "out of memory: no records for that one, and the next is made");
			idle();
			g_poolThrows = true;
			const auto here = q.Add(geometry(), 1);
			g_poolThrows = false;
			const auto next = q.Add(geometry(), 1);
			Check(here->done && here->words == want && done(next), "a pool that cannot take the lane: made here, and the next has a lane again");
			idle();
			g_madeAt = THREAD_PRIORITY_IDLE;
			(void)done(q.Add(big, 1));
			idle();
			Check(g_madeAt == THREAD_PRIORITY_NORMAL && g_left == 0, "a block is made at normal priority, and the worker has its own again after it");
			g_madeAt = -100;
			g_polls = 0;
			q.Tidy();
			const int asked = g_polls.exchange(0);
			q.Tidy();
			Check(asked > 0 && g_polls == 0, "ended lanes are forgotten");

			g_hold = true;
			g_started = 0;
			std::vector<std::shared_ptr<Queue::Job>> held;
			for (int k = 0; k < 10; ++k)
				held.push_back(q.Add(geometry(), 2));
			Check(g_started == 2, "no more lanes than asked for");
			q.Clear();
			const auto later = q.Add(geometry(), 2);
			g_hold = false;
			Check(done(later) && later->words == want, "a queue that was cleared goes on");
			idle();
			bool none = true;
			for (const auto& j : held)
				none = none && !j->done && j->words.empty();
			Check(none, "what was cleared is not made");

			g_hold = true;
			std::shared_ptr<Queue::Job> orphan, left;
			{
				Queue d;
				d.SetInPlace(false);
				orphan = d.Add(geometry(), 1);
			}
			Queue x;
			x.SetInPlace(false);
			left = x.Add(geometry(), 1);
			x.Abandon();
			x.Clear();
			x.Tidy();
			g_hold = false;
			idle();
			Check(!orphan->done && orphan->words.empty(), "nor what is left when a queue goes");
			Check(left->done && x.Add(geometry(), 1)->done, "an abandoned queue touches its lock no more: its lanes end by themselves");
		}
		g_noPool = true;
		Queue bare, placed;
		bare.SetInPlace(false);
		placed.SetInPlace(true);
		const auto a = bare.Add(geometry(), 1), b = placed.Add(geometry(), 1);
		Check(a->done && a->words == want && b->done && b->words == want, "without workers, or in place, Add makes it");
	}
#endif
	std::printf("%s (%d failed)\n", g_failed ? "FAILED" : "all passed", g_failed);
	return g_failed ? 1 : 0;
}
