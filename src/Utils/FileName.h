#pragma once

#include <Windows.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

/**
 * @brief Between text and the names of files the user makes (presets, themes, records). Text is UTF-8 throughout: what the menu's fields give and
 * show. std::filesystem's own way from a std::string goes by the system's code page: it throws on a Chinese name of an odd number of characters,
 * and path::string() throws on a name that code page does not have.
 *
 * Saving, reading and listing all use these, so that what was saved is found again. None of them throws on any name. No game types:
 * tools/safe_write_test.cpp compiles this file.
 */
namespace Util::FileName
{
	/// A path from UTF-8. A byte that is not UTF-8 becomes the replacement character.
	[[nodiscard]] inline std::filesystem::path PathFrom(std::string_view a_text)
	{
		std::wstring wide;
		if (!a_text.empty()) {
			const int size = static_cast<int>(a_text.size());
			wide.resize(static_cast<std::size_t>(::MultiByteToWideChar(CP_UTF8, 0, a_text.data(), size, nullptr, 0)));
			::MultiByteToWideChar(CP_UTF8, 0, a_text.data(), size, wide.data(), static_cast<int>(wide.size()));
		}
		return std::filesystem::path(std::move(wide));
	}

	[[nodiscard]] inline std::string TextOf(std::wstring_view a_wide)
	{
		std::string text;
		if (!a_wide.empty()) {
			const int size = static_cast<int>(a_wide.size());
			text.resize(static_cast<std::size_t>(::WideCharToMultiByte(CP_UTF8, 0, a_wide.data(), size, nullptr, 0, nullptr, nullptr)));
			::WideCharToMultiByte(CP_UTF8, 0, a_wide.data(), size, text.data(), static_cast<int>(text.size()), nullptr, nullptr);
		}
		return text;
	}
	/// UTF-8 from a path, for the menu, the log and settings.
	[[nodiscard]] inline std::string TextOf(const std::filesystem::path& a_path) { return TextOf(std::wstring_view(a_path.native())); }

	/// The system's own messages come in the system's code page.
	[[nodiscard]] inline std::string FromSystem(std::string_view a_text)
	{
		std::wstring wide;
		if (!a_text.empty()) {
			const int size = static_cast<int>(a_text.size());
			wide.resize(static_cast<std::size_t>(::MultiByteToWideChar(CP_ACP, 0, a_text.data(), size, nullptr, 0)));
			::MultiByteToWideChar(CP_ACP, 0, a_text.data(), size, wide.data(), static_cast<int>(wide.size()));
		}
		return TextOf(std::wstring_view(wide));
	}

	inline constexpr std::size_t kLongest = 120;  ///< of a file name without its extension, in UTF-16 units: leaves room for the folders before it

	/// The name a file can have, without extension, for a name the user gave. A name that a file can have already stays as it is; applied twice it
	/// changes nothing more.
	[[nodiscard]] inline std::wstring StemFor(std::string_view a_name)
	{
		std::wstring stem = PathFrom(a_name).native();
		if (stem.size() > 5 && ::_wcsicmp(stem.c_str() + stem.size() - 5, L".json") == 0)
			stem.resize(stem.size() - 5);
		for (wchar_t& c : stem)
			if (c < 32 || std::wstring_view(L"\\/:*?\"<>|").find(c) != std::wstring_view::npos)
				c = L'_';
		if (stem.size() > kLongest) {
			// Two long names that begin alike stay two files.
			std::uint32_t hash = 2166136261u;
			for (const wchar_t c : stem)
				hash = (hash ^ static_cast<std::uint32_t>(c)) * 16777619u;
			std::size_t keep = kLongest - 9;
			if (stem[keep - 1] >= 0xD800 && stem[keep - 1] <= 0xDBFF)
				--keep;  // not through the middle of a character
			wchar_t tail[10];
			::swprintf_s(tail, L"~%08x", hash);
			stem = stem.substr(0, keep) + tail;
		}
		if (stem.empty())
			stem = L"_";
		if (stem.back() == L' ' || stem.back() == L'.')
			stem.back() = L'_';  // Windows drops them
		std::wstring device = stem.substr(0, stem.find(L'.'));
		std::transform(device.begin(), device.end(), device.begin(), [](wchar_t c) { return static_cast<wchar_t>(::towupper(c)); });
		const bool numbered = device.size() == 4 && (device.starts_with(L"COM") || device.starts_with(L"LPT")) && device[3] >= L'0' && device[3] <= L'9';
		if (numbered || device == L"CON" || device == L"PRN" || device == L"AUX" || device == L"NUL")
			stem.insert(stem.begin(), L'_');
		return stem;
	}

	/// The .json file for a_name in a_folder: to write, and to read.
	[[nodiscard]] inline std::filesystem::path JsonFor(const std::filesystem::path& a_folder, std::string_view a_name) { return a_folder / (StemFor(a_name) + L".json"); }

	/// The name a file is shown by.
	[[nodiscard]] inline std::string NameOf(const std::filesystem::path& a_file) { return TextOf(a_file.stem()); }

	/// The .json files of a folder, by name. Empty when it cannot be read.
	[[nodiscard]] inline std::vector<std::filesystem::path> JsonIn(const std::filesystem::path& a_folder)
	{
		std::vector<std::filesystem::path> files;
		std::error_code ec;
		for (auto it = std::filesystem::directory_iterator(a_folder, ec); !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
			std::error_code ignored;
			if (it->is_regular_file(ignored) && it->path().extension() == L".json")
				files.push_back(it->path());
		}
		std::sort(files.begin(), files.end());
		return files;
	}
}
