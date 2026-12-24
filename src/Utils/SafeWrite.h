#pragma once

#include <Windows.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

/**
 * @brief The one way to overwrite a file the user keeps (settings, presets, lists): it holds the old content or the complete new one, never less.
 *
 * The content is made first, in memory. It goes to a temporary file next to the target, is read back and compared, and only then takes the
 * target's place in one step. Whatever fails before that step leaves the target as it was.
 *
 * No game types: tools/safe_write_test.cpp compiles this file.
 */
namespace Util::SafeWrite
{
	/// The system calls, so that the test can make one fail.
	struct Disk
	{
		static bool Write(HANDLE a_file, const char* a_bytes, DWORD a_size, DWORD& o_written) { return ::WriteFile(a_file, a_bytes, a_size, &o_written, nullptr) != 0; }
		static bool Replace(const std::filesystem::path& a_from, const std::filesystem::path& a_to)
		{
			// Never by copying: a copy that stops half way is what this file is for.
			return ::MoveFileExW(a_from.c_str(), a_to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
		}
	};

	/// Lines end as a stream opened as text ends them.
	[[nodiscard]] inline std::string AsText(std::string_view a_text)
	{
		std::string out;
		out.reserve(a_text.size() + static_cast<std::size_t>(std::count(a_text.begin(), a_text.end(), '\n')));
		for (const char c : a_text) {
			if (c == '\n')
				out += '\r';
			out += c;
		}
		return out;
	}

	/// JSON as text; a byte that is not UTF-8 becomes the replacement character instead of an exception.
	template <class Json>
	[[nodiscard]] std::string Dump(const Json& a_json, int a_indent = -1)
	{
		return a_json.dump(a_indent, ' ', false, Json::error_handler_t::replace);
	}

	/// Empty: written. Else why not; the target is untouched then.
	template <class D = Disk>
	[[nodiscard]] std::string Replace(const std::filesystem::path& a_target, std::string_view a_bytes)
	{
		std::filesystem::path temporary = a_target;
		temporary += L".tmp";
		const auto failed = [&](const char* a_what) {
			const DWORD error = ::GetLastError();
			std::error_code ec;
			std::filesystem::remove(temporary, ec);
			return std::string(a_what) + " (error " + std::to_string(error) + ")";
		};

		const HANDLE file = ::CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE)
			return "the temporary file next to it could not be made (error " + std::to_string(::GetLastError()) + ")";
		bool written = true;
		for (std::size_t done = 0; written && done < a_bytes.size();) {
			DWORD count = 0;
			const auto size = static_cast<DWORD>(std::min<std::size_t>(a_bytes.size() - done, 1u << 20));
			written = D::Write(file, a_bytes.data() + done, size, count) && count > 0;
			done += count;
		}
		written = written && ::FlushFileBuffers(file) != 0;
		const DWORD error = ::GetLastError();
		::CloseHandle(file);
		::SetLastError(error);
		if (!written)
			return failed("the disk did not take all of it");

		bool same = false;
		{
			std::ifstream back(temporary, std::ios::binary);
			const std::string read{ std::istreambuf_iterator<char>(back), std::istreambuf_iterator<char>() };
			same = back && read == a_bytes;
		}  // (closed: an open file cannot be removed or moved)
		if (!same)
			return failed("what was written does not read back the same");
		if (!D::Replace(temporary, a_target))
			return failed("the finished file could not take its place");
		return {};
	}

	/// The same with the exceptions of a_make (which returns the bytes) told as a reason.
	template <class D = Disk, class Maker>
	[[nodiscard]] std::string Make(const std::filesystem::path& a_target, Maker&& a_make)
	{
		try {
			const std::string bytes = a_make();
			return Replace<D>(a_target, bytes);
		} catch (const std::exception& e) {
			return e.what();
		}
	}
}
