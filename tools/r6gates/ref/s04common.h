#pragma once
// (S0.4 round 4) Shared readers of the S0.4 tools (s04diff.cpp, s04r4.cpp): replay dumps and the reference blocker files.
#include "common.h"
namespace s04
{
	using namespace ref;
	struct Img
	{
		std::vector<std::uint8_t> bytes;
		std::uint32_t rowBytes = 0, w = 0, h = 0;
		bool ok = false;
	};
	inline Img LoadDump(const fs::path& a_dir, const char* a_name)
	{
		Img m;
		json d;
		if (!LoadJson(a_dir / (std::string(a_name) + ".json"), d))
			return m;
		std::ifstream in(a_dir / (std::string(a_name) + ".bin"), std::ios::binary);
		m.bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
		m.rowBytes = d.value("rowBytes", 0u);
		m.w = d.value("width", 0u);
		m.h = d.value("height", 0u);
		m.ok = !m.bytes.empty() && m.rowBytes;
		return m;
	}
	struct LightVis
	{
		std::uint32_t rect[4]{};
		std::vector<float> v;
	};
	inline std::map<std::uint32_t, LightVis> ReadRle(const fs::path& a_file)
	{
		std::map<std::uint32_t, LightVis> m;
		std::ifstream in(a_file, std::ios::binary);
		std::uint32_t h[6];
		while (in.read(reinterpret_cast<char*>(h), sizeof(h))) {
			LightVis lv;
			std::memcpy(lv.rect, h + 1, 16);
			std::vector<std::uint16_t> rle(static_cast<std::size_t>(h[5]) * 2);
			in.read(reinterpret_cast<char*>(rle.data()), static_cast<std::streamsize>(rle.size() * 2));
			for (std::size_t k = 0; k + 1 < rle.size(); k += 2)
				lv.v.insert(lv.v.end(), static_cast<std::size_t>(rle[k + 1]) + 1, HalfToFloat(rle[k]));
			m[h[0]] = std::move(lv);
		}
		return m;
	}
	inline std::map<std::uint32_t, std::pair<std::array<std::uint32_t, 4>, std::vector<std::uint32_t>>> ReadBlockerRle(const fs::path& a_file)
	{
		std::map<std::uint32_t, std::pair<std::array<std::uint32_t, 4>, std::vector<std::uint32_t>>> m;
		std::ifstream in(a_file, std::ios::binary);
		std::uint32_t h[6];
		while (in.read(reinterpret_cast<char*>(h), sizeof(h))) {
			auto& e = m[h[0]];
			std::memcpy(e.first.data(), h + 1, 16);
			std::vector<std::uint32_t> runs(static_cast<std::size_t>(h[5]) * 2);
			in.read(reinterpret_cast<char*>(runs.data()), static_cast<std::streamsize>(runs.size() * 4));
			for (std::size_t k = 0; k + 1 < runs.size(); k += 2)
				e.second.insert(e.second.end(), runs[k + 1], runs[k]);
		}
		return m;
	}
}
