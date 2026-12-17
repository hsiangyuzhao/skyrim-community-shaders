// (R3 step 2) Offline check of src/Features/RayTracing/SheetPairing.h: sheet states, texel density and the record byte on synthetic cards.
// Build (x64 Native Tools prompt, in the repo): cl /std:c++20 /EHsc /O2 /W4 /WX /nologo /I src tools\sheet_pairing_test.cpp && sheet_pairing_test.exe
// The facing rule itself is fixed on the GPU by tools\sheet_facing_test; this test checks the CPU side of it (SheetCounts) on flipped sheets.
#include "Features/RayTracing/SheetPairing.h"

#include <cstdio>
#include <vector>

namespace
{
	struct Vertex
	{
		float position[3];
		std::uint32_t bones;
		float weights[4];
	};
	std::uint32_t Half(float a_f)  // exact for the small binary fractions used here
	{
		if (a_f == 0.0f)
			return 0u;
		const std::uint32_t b = std::bit_cast<std::uint32_t>(a_f);
		const std::uint32_t sign = (b >> 16) & 0x8000u;
		const int e = static_cast<int>((b >> 23) & 0xFFu) - 127 + 15;
		return sign | (static_cast<std::uint32_t>(e) << 10) | ((b >> 13) & 0x3FFu);
	}
	struct Mesh
	{
		std::vector<Vertex> v;
		std::vector<std::uint32_t> idx;
		std::vector<std::uint32_t> corners;
		// One triangle; a_flip reverses its winding (corners 1 and 2 swapped, texcoords follow their corners).
		void Tri(const float a_p[3][3], const float a_uv[3][2], bool a_flip, float a_offset = 0.0f, std::uint32_t a_bone = 0)
		{
			const int order[3] = { 0, a_flip ? 2 : 1, a_flip ? 1 : 2 };
			const std::uint32_t base = static_cast<std::uint32_t>(v.size());
			for (int c = 0; c < 3; ++c) {
				const int k = order[c];
				Vertex x{ { a_p[k][0], a_p[k][1], a_p[k][2] + a_offset }, a_bone, { 1.0f, 0.0f, 0.0f, 0.0f } };
				v.push_back(x);
				idx.push_back(base + c);
				corners.push_back(Half(a_uv[k][0]) | (Half(a_uv[k][1]) << 16));
			}
			corners.push_back(0x00FFFFFFu);  // the vertex alphas
		}
	};
	const float kP[3][3] = { { 0, 0, 0 }, { 4, 0, 0 }, { 0, 8, 0 } };
	const float kUv[3][2] = { { 0, 0 }, { 0.25f, 0 }, { 0, 0.5f } };
	const float kP2[3][3] = { { 10, 0, 0 }, { 14, 0, 0 }, { 10, 8, 0 } };
}

int main()
{
	int failures = 0, checks = 0;
	const auto check = [&](bool a_ok, const char* a_what) {
		++checks;
		if (!a_ok && ++failures < 30)
			std::printf("  FAIL: %s\n", a_what);
	};
	using namespace RayTracingSheets;
	{  // A card and its flipped copy 0.01 u away: one pair.
		Mesh m;
		m.Tri(kP, kUv, false);
		m.Tri(kP, kUv, true, 0.01f);
		const auto r = PairSheets(m.v, m.idx, m.corners);
		check(r.state[0] == kSheetPaired && r.state[1] == kSheetPaired && r.paired == 2, "front / back pair");
		// Exactly one of the two sheets counts for any ray through them (both directions).
		const float up[3] = { 0, 0, 1 }, down[3] = { 0, 0, -1 };
		for (const float* d : { up, down }) {
			const bool a = SheetCounts(m.v[0].position, m.v[1].position, m.v[2].position, d);
			const bool b = SheetCounts(m.v[3].position, m.v[4].position, m.v[5].position, d);
			check(a != b, "exactly one sheet of a pair counts per direction");
		}
	}
	{  // The same winding at the same place: a duplicate.
		Mesh m;
		m.Tri(kP, kUv, false);
		m.Tri(kP, kUv, false, 0.02f);
		const auto r = PairSheets(m.v, m.idx, m.corners);
		check(r.state[0] == kSheetSingle && r.state[1] == kSheetDuplicate && r.duplicates == 1, "same-winding duplicate");
	}
	{  // Four coincident copies (front, back, front again, back again): one pair, two duplicates.
		Mesh m;
		m.Tri(kP, kUv, false);
		m.Tri(kP, kUv, true, 0.01f);
		m.Tri(kP, kUv, false, 0.02f);
		m.Tri(kP, kUv, true, 0.03f);
		const auto r = PairSheets(m.v, m.idx, m.corners);
		check(r.paired == 2 && r.duplicates == 2, "four copies: one pair and two duplicates");
		check(r.state[0] == kSheetPaired && r.state[1] == kSheetPaired, "four copies: the first front / back pair is the counted one");
	}
	{  // Too far apart (0.2 u > kSheetGap), other texcoords, other bones: no pair.
		Mesh far, uv, bone, lone;
		far.Tri(kP, kUv, false);
		far.Tri(kP, kUv, true, 0.2f);
		const float otherUv[3][2] = { { 0.5f, 0 }, { 0.75f, 0 }, { 0.5f, 0.5f } };
		uv.Tri(kP, kUv, false);
		uv.Tri(kP, otherUv, true, 0.01f);
		bone.Tri(kP, kUv, false, 0.0f, 0);
		bone.Tri(kP, kUv, true, 0.01f, 1);
		lone.Tri(kP, kUv, false);
		lone.Tri(kP2, kUv, true);
		for (const Mesh* m : { &far, &uv, &bone, &lone }) {
			const auto r = PairSheets(m->v, m->idx, m->corners);
			check(r.paired == 0 && r.duplicates == 0, "no pair: too far, other texcoords, other bones or another place");
		}
	}
	{  // Texel density: 0.25 x 0.5 texcoords over 4 x 8 units -> sqrt(0.0625 / 16) = 1/16 per unit; the byte 8 log2(1/16) + 128 = 96.
		Mesh m;
		m.Tri(kP, kUv, false);
		const auto r = PairSheets(m.v, m.idx, m.corners);
		check(std::abs(r.uvPerUnit - 1.0f / 16.0f) < 1e-6f, "texel density");
		check(DensityByte(r.uvPerUnit) == 96u && DensityByte(0.0f) == 0u, "density byte");
		std::vector<std::uint32_t> c = m.corners;
		WriteSheetState(c, { static_cast<std::uint8_t>(kSheetPaired) });
		check(c[3] == (0x00FFFFFFu | (1u << 24)) && c[0] == m.corners[0], "sheet state in the top byte, vertex alphas kept");
	}
	{  // Half decode.
		check(HalfToFloat(Half(0.25f)) == 0.25f && HalfToFloat(0x3C00u) == 1.0f && HalfToFloat(0xC000u) == -2.0f && HalfToFloat(0x0001u) > 0.0f, "half decode");
	}
	std::printf("%d checks, %d failures: %s\n", checks, failures, failures ? "FAIL" : "PASS");
	return failures ? 1 : 0;
}
