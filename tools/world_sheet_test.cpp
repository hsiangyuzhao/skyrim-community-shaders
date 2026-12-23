// (fix54m F2) The Own Reversed Sheet mesh check (reviews\r1-world-receivers-2026-12-19.md, "Offline check"), on a world cut-out shape of a scene
// snapshot (read only). It runs the Backend's own pairing (SheetPairing.h PairWorldSheets / WorldSheetByte) on the shape's rest mesh and then the
// CPU form of the shader rule (RayOrigin.hlsli WorldRestart + RO_SHEET_SKIP) on samples of every triangle:
//   start = P + n x 0.03 (an R1-like start off the visible sheet), ray toward the sun (object space), blockers = the shape's other triangles within 0.6 u;
//   with the rule: a triangle whose face is the other way round from the own one (for this ray) is skipped while t |cos| <= g + 2 e,
//   only on samples whose own triangle faces the sun (the cloth's other face keeps its shadow).
// Build (x64 VS prompt): cl /nologo /std:c++latest /O2 /EHsc /I..\src\Features\RayTracing world_sheet_test.cpp
// Run: world_sheet_test <meshes.bin> <vertex offset> <vertices> <index offset> <triangles> <toSun x y z (world)> <rotate r00 .. r22 (row-major)>
//   Vertices: stride 32, float3 position at 0, half2 texcoord at 16 (vertexDesc 0003b00007650408); indices uint16.

#include "SheetPairing.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>

namespace
{
	struct V3
	{
		double x, y, z;
	};
	V3 Sub(V3 a, V3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
	V3 Add(V3 a, V3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
	V3 Mul(V3 a, double s) { return { a.x * s, a.y * s, a.z * s }; }
	double Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
	V3 Cross(V3 a, V3 b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
	V3 Norm(V3 a)
	{
		const double l = std::sqrt(Dot(a, a));
		return l > 0 ? Mul(a, 1.0 / l) : a;
	}
	// Moeller-Trumbore, both faces; t > 0.
	bool Hit(V3 o, V3 d, V3 p0, V3 p1, V3 p2, double& t)
	{
		const V3 e1 = Sub(p1, p0), e2 = Sub(p2, p0), pv = Cross(d, e2);
		const double det = Dot(e1, pv);
		if (std::abs(det) < 1e-12)
			return false;
		const double inv = 1.0 / det;
		const V3 tv = Sub(o, p0);
		const double u = Dot(tv, pv) * inv;
		if (u < 0 || u > 1)
			return false;
		const V3 qv = Cross(tv, e1);
		const double v = Dot(d, qv) * inv;
		if (v < 0 || u + v > 1)
			return false;
		t = Dot(e2, qv) * inv;
		return t > 0;
	}
}

int main(int argc, char** argv)
{
	if (argc < 18) {
		std::fprintf(stderr, "usage: see the top of world_sheet_test.cpp\n");
		return 2;
	}
	const std::uint64_t voff = std::strtoull(argv[2], nullptr, 10), ioff = std::strtoull(argv[4], nullptr, 10);
	const std::uint32_t vcount = std::strtoul(argv[3], nullptr, 10), tcount = std::strtoul(argv[5], nullptr, 10);
	const V3 sunW = { std::atof(argv[6]), std::atof(argv[7]), std::atof(argv[8]) };
	double r[9];
	for (int i = 0; i < 9; ++i)
		r[i] = std::atof(argv[9 + i]);
	// world = R local: local = R^T world.
	const V3 L = Norm({ r[0] * sunW.x + r[3] * sunW.y + r[6] * sunW.z, r[1] * sunW.x + r[4] * sunW.y + r[7] * sunW.z, r[2] * sunW.x + r[5] * sunW.y + r[8] * sunW.z });

	std::ifstream f(argv[1], std::ios::binary);
	std::vector<std::uint8_t> vb(static_cast<std::size_t>(vcount) * 32), ib(static_cast<std::size_t>(tcount) * 6);
	f.seekg(static_cast<std::streamoff>(voff));
	f.read(reinterpret_cast<char*>(vb.data()), static_cast<std::streamsize>(vb.size()));
	f.seekg(static_cast<std::streamoff>(ioff));
	f.read(reinterpret_cast<char*>(ib.data()), static_cast<std::streamsize>(ib.size()));
	if (!f) {
		std::fprintf(stderr, "read failed\n");
		return 1;
	}
	std::vector<float> positions(static_cast<std::size_t>(vcount) * 3);
	std::vector<std::uint32_t> uv(vcount), indices(static_cast<std::size_t>(tcount) * 3);
	for (std::uint32_t v = 0; v < vcount; ++v) {
		std::memcpy(&positions[v * 3], vb.data() + v * 32, 12);
		std::memcpy(&uv[v], vb.data() + v * 32 + 16, 4);
	}
	for (std::size_t i = 0; i < indices.size(); ++i) {
		std::uint16_t x;
		std::memcpy(&x, ib.data() + i * 2, 2);
		indices[i] = x;
	}
	// PackAlphaCorners' output: uv0, uv1, uv2, alphas (alphas 1).
	std::vector<std::uint32_t> packed(static_cast<std::size_t>(tcount) * 4);
	for (std::uint32_t t = 0; t < tcount; ++t) {
		for (int c = 0; c < 3; ++c)
			packed[t * 4 + c] = uv[indices[t * 3 + c]];
		packed[t * 4 + 3] = 0xFFFFFFu;
	}
	const auto sheets = RayTracingSheets::PairWorldSheets(positions, indices, packed);
	const std::uint32_t byte = RayTracingSheets::WorldSheetByte(sheets);
	const double g = byte >= RayTracingSheets::kWorldSheetByteBase ?
	                     double(byte - RayTracingSheets::kWorldSheetByteBase) * RayTracingSheets::kWorldSheetGapCap / double(255u - RayTracingSheets::kWorldSheetByteBase) :
	                     -1.0;
	std::printf("pairing: %u of %u triangles have a flipped partner; shape gap %.3f u (byte %u, decoded %.3f u)\n", sheets.paired, tcount, sheets.gap, byte, g);

	auto P = [&](std::uint32_t t, int c) {
		const float* p = &positions[indices[t * 3 + c] * 3];
		return V3{ p[0], p[1], p[2] };
	};
	const double kStart = 0.03, kReach = 0.6, kErr = 0.02;
	static const double kBary[7][2] = { { 1.0 / 3, 1.0 / 3 }, { 0.1, 0.1 }, { 0.8, 0.1 }, { 0.1, 0.8 }, { 0.45, 0.1 }, { 0.1, 0.45 }, { 0.45, 0.45 } };
	// [part][lit side]: samples, blocked (old), blocked (rule)
	std::uint32_t n[2][2] = {}, before[2][2] = {}, after[2][2] = {};
	for (std::uint32_t a = 0; a < tcount; ++a) {
		const V3 na = Norm(Cross(Sub(P(a, 1), P(a, 0)), Sub(P(a, 2), P(a, 0))));
		const double cosA = Dot(na, L);
		const int lit = cosA > 0.0 ? 1 : 0;
		const int part = na.z > 0.5 || na.z < -0.5 ? 0 : 1;  // 0 roof top, 1 hanging panel
		for (const auto& b : kBary) {
			const V3 p = Add(Add(Mul(P(a, 0), 1 - b[0] - b[1]), Mul(P(a, 1), b[0])), Mul(P(a, 2), b[1]));
			const V3 o = Add(p, Mul(na, lit ? kStart : -kStart));  // off the sheet, to the light's side (as WorldRestart's restarted ray)
			bool hitOld = false, hitNew = false;
			for (std::uint32_t c = 0; c < tcount; ++c) {
				if (c == a)
					continue;
				double t;
				if (!Hit(o, L, P(c, 0), P(c, 1), P(c, 2), t) || t > kReach)
					continue;
				hitOld = true;
				const V3 nc = Norm(Cross(Sub(P(c, 1), P(c, 0)), Sub(P(c, 2), P(c, 0))));
				const bool opposite = (Dot(nc, L) > 0.0) != (cosA > 0.0);
				const bool skip = g >= 0.0 && lit && opposite && t * std::max(std::abs(cosA), 0.05) <= g + 2 * kErr;
				if (!skip) {
					hitNew = true;
					if (std::getenv("WST_VERBOSE") && lit)
						std::printf("  kept: own %u other %u opposite %d t %.3f t|cos| %.3f\n", a, c, opposite ? 1 : 0, t, t * std::abs(cosA));
				}
			}
			++n[part][lit];
			before[part][lit] += hitOld;
			after[part][lit] += hitNew;
		}
	}
	const char* parts[2] = { "roof top", "hanging panel" };
	for (int part = 0; part < 2; ++part)
		for (int lit = 1; lit >= 0; --lit)
			std::printf("%-14s %-16s samples %5u  blocked by the shape within %.1f u: 54l %5u (%5.1f %%)  rule %5u (%5.1f %%)\n", parts[part], lit ? "sunlit side" : "side away", n[part][lit],
				kReach, before[part][lit], n[part][lit] ? 100.0 * before[part][lit] / n[part][lit] : 0.0, after[part][lit], n[part][lit] ? 100.0 * after[part][lit] / n[part][lit] : 0.0);
	return 0;
}
