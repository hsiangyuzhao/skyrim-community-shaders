#pragma once

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

/**
 * (V0) The one retention rule of the CompileShader disk cache (Data/ShaderCache/CompileShader).
 *
 * Entries are named by their own compile inputs, so they never go stale; the only reason to drop one is that nothing uses it any
 * more. Every entry a session uses carries a time at or after that session's start: a fresh compile writes it then, and a hit renews
 * its time (Util::D3D, CompileBytecode). A start counts as complete once its game-start compile ran to the end, neither skipped nor
 * quit (ShaderCache::RecordCompleteStart). An entry is dropped only when it is older than the kUnusedStarts-th most recent complete
 * start, i.e. none of the last kUnusedStarts complete starts used it. There is no size limit: a folder over kWarnBytes is only
 * reported. Fewer than kUnusedStarts records (a missing or unreadable record counts as none) drop nothing.
 */
namespace Util::CompileShaderRetention
{
	using Ticks = std::filesystem::file_time_type::rep;

	inline constexpr std::string_view kHeader = "cs-compileshader-starts-v1";
	inline constexpr std::wstring_view kRecordName = L"Starts.record";
	inline constexpr std::size_t kUnusedStarts = 3;           ///< complete starts an entry must go unused before it is dropped
	inline constexpr std::size_t kKeptRecords = 8;            ///< most recent complete starts kept on record
	inline constexpr std::uintmax_t kWarnBytes = 1ull << 30;  ///< reported only, never a reason to drop anything

	inline Ticks Now() { return std::filesystem::file_time_type::clock::now().time_since_epoch().count(); }

	/** @brief The complete starts on record, most recent first; empty when the record is missing or unreadable in any line. */
	inline std::vector<Ticks> ReadStarts(const std::filesystem::path& a_dir)
	{
		std::ifstream ifs(a_dir / kRecordName, std::ios::binary);
		if (!ifs)
			return {};
		const auto trim = [](std::string& line) {
			while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' '))
				line.pop_back();
		};
		std::string line;
		if (!std::getline(ifs, line))
			return {};
		trim(line);
		if (line != kHeader)
			return {};
		std::vector<Ticks> starts;
		while (std::getline(ifs, line)) {
			trim(line);
			if (line.empty())
				continue;
			Ticks value = 0;
			const auto [end, error] = std::from_chars(line.data(), line.data() + line.size(), value);
			if (error != std::errc{} || end != line.data() + line.size() || value <= 0)
				return {};
			starts.push_back(value);
		}
		std::sort(starts.begin(), starts.end(), std::greater<>());
		starts.erase(std::unique(starts.begin(), starts.end()), starts.end());
		return starts;
	}

	/** @brief Writes the record through a temp file and a rename, so a crash mid-write leaves the previous record. */
	inline bool WriteStarts(const std::filesystem::path& a_dir, const std::vector<Ticks>& a_starts, std::wstring_view a_tempTag)
	{
		std::string text(kHeader);
		text += '\n';
		for (const auto start : a_starts)
			text += std::format("{}\n", start);
		std::error_code ec;
		std::filesystem::create_directories(a_dir, ec);
		const auto recordPath = a_dir / kRecordName;
		const auto tempPath = a_dir / std::format(L"{}.{}.tmp", kRecordName, a_tempTag);
		{
			std::ofstream ofs(tempPath, std::ios::binary | std::ios::trunc);
			if (!ofs || !ofs.write(text.data(), static_cast<std::streamsize>(text.size()))) {
				ofs.close();
				std::filesystem::remove(tempPath, ec);
				return false;
			}
		}
		std::filesystem::rename(tempPath, recordPath, ec);
		if (ec) {
			std::filesystem::remove(tempPath, ec);
			return false;
		}
		return true;
	}

	/**
	 * @brief Adds this session's start to the record; call only once the session's game-start compile ran to the end.
	 * Records later than this start are dropped first: written under a clock that has since been set back, they cannot be compared.
	 * @return The number of complete starts on record afterwards, or 0 when the record could not be written.
	 */
	inline std::size_t RecordCompleteStart(const std::filesystem::path& a_dir, Ticks a_sessionStart, std::wstring_view a_tempTag)
	{
		auto starts = ReadStarts(a_dir);
		std::erase_if(starts, [&](Ticks t) { return t >= a_sessionStart; });
		starts.insert(starts.begin(), a_sessionStart);
		if (starts.size() > kKeptRecords)
			starts.resize(kKeptRecords);
		return WriteStarts(a_dir, starts, a_tempTag) ? starts.size() : 0;
	}

	struct Result
	{
		std::size_t entries = 0;          ///< .cso entries found
		std::uintmax_t bytes = 0;         ///< their total size
		std::size_t starts = 0;           ///< complete starts on record
		std::size_t dropped = 0;          ///< entries dropped by the rule
		std::uintmax_t droppedBytes = 0;  ///< their total size
		bool clockBehind = false;         ///< the cutoff lies after this session's start: nothing dropped
	};

	/**
	 * @brief Applies the rule to the folder; call once per session, before any CompileShader entry is used.
	 * @param a_sessionStart This session's start (Now() before the first entry is used): no entry at or after it is ever dropped.
	 */
	inline Result Apply(const std::filesystem::path& a_dir, Ticks a_sessionStart)
	{
		Result result;
		const auto starts = ReadStarts(a_dir);
		result.starts = starts.size();
		const bool canDrop = starts.size() >= kUnusedStarts;
		const Ticks cutoff = canDrop ? starts[kUnusedStarts - 1] : 0;
		if (canDrop && cutoff > a_sessionStart)
			result.clockBehind = true;
		std::error_code ec;
		for (std::filesystem::directory_iterator it(a_dir, ec), end; !ec && it != end; it.increment(ec)) {
			std::error_code fe;
			if (!it->is_regular_file(fe))
				continue;
			auto extension = it->path().extension().wstring();
			std::transform(extension.begin(), extension.end(), extension.begin(), ::towlower);
			if (extension != L".cso")
				continue;
			const auto size = it->file_size(fe);
			const auto bytes = fe ? 0 : size;
			++result.entries;
			result.bytes += bytes;
			if (!canDrop || result.clockBehind)
				continue;
			std::error_code te;
			const auto time = it->last_write_time(te);
			// Unreadable time: kept (only an entry proven older than the cutoff goes).
			if (te || time.time_since_epoch().count() >= cutoff)
				continue;
			std::error_code re;
			if (std::filesystem::remove(it->path(), re)) {
				++result.dropped;
				result.droppedBytes += bytes;
			}
		}
		return result;
	}
}
