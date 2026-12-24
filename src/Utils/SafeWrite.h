#pragma once

#include "Utils/FileName.h"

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
 * Where that step cannot be done (a mod manager may put a new file on another drive than the old one), the old content is kept in a second file
 * while the target is written over, and put back if that fails; FinishInterrupted puts it back after a crash.
 *
 * The target is a path, never a std::string: the way from one to the other can throw (Utils/FileName.h) and would do so outside of this file.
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
		static void Wait() { ::Sleep(20); }
	};
	inline constexpr int kTries = 10;  ///< a scanner or an editor may hold the file for a moment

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

	namespace Detail
	{
		inline std::filesystem::path With(const std::filesystem::path& a_target, const wchar_t* a_ending)
		{
			auto path = a_target;
			path += a_ending;
			return path;
		}
		inline std::string Told(const char* a_what, DWORD a_error) { return std::string(a_what) + " (error " + std::to_string(a_error) + ")"; }
		inline void Remove(const std::filesystem::path& a_file)
		{
			std::error_code ec;
			std::filesystem::remove(a_file, ec);
		}
		inline bool Read(const std::filesystem::path& a_file, std::string& o_bytes)
		{
			std::ifstream in(a_file, std::ios::binary);
			if (!in)
				return false;
			o_bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
			return !in.bad();
		}

		/// All of a_bytes into a_file, over whatever it holds, and read back.
		template <class D>
		std::string WriteWhole(const std::filesystem::path& a_file, std::string_view a_bytes)
		{
			const HANDLE file = ::CreateFileW(a_file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (file == INVALID_HANDLE_VALUE)
				return Told("the file could not be opened for writing", ::GetLastError());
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
			if (!written)
				return Told("the disk did not take all of it", error);
			std::string read;
			if (!Read(a_file, read) || read != a_bytes)
				return "what was written does not read back the same";
			return {};
		}

		/// a_temporary holds the new content, whole; the target is on another drive.
		template <class D>
		std::string WriteOver(const std::filesystem::path& a_target, const std::filesystem::path& a_temporary, std::string_view a_bytes)
		{
			const auto keep = With(a_target, L".old");
			std::string old;
			if (!Read(a_target, old))
				return "the old file could not be read, to keep it while it is written over";
			if (auto error = WriteWhole<D>(keep, old); !error.empty()) {
				Remove(keep);
				return "no copy of the old file could be made: " + error;
			}
			auto error = WriteWhole<D>(a_target, a_bytes);
			if (error.empty()) {
				Remove(keep);
				Remove(a_temporary);
				return {};
			}
			if (const auto again = WriteWhole<Disk>(a_target, old); !again.empty())
				return error + "; the old content is in " + FileName::TextOf(keep);  // both files stay: FinishInterrupted
			Remove(keep);
			return error;
		}
	}

	/// Empty: written. Else why not; the target is untouched then.
	template <class D = Disk>
	[[nodiscard]] std::string Replace(const std::filesystem::path& a_target, std::string_view a_bytes)
	{
		const auto temporary = Detail::With(a_target, L".tmp");
		if (auto error = Detail::WriteWhole<D>(temporary, a_bytes); !error.empty()) {
			Detail::Remove(temporary);
			return "the new content could not be written next to it: " + error;
		}
		DWORD error = 0;
		for (int i = 0; i < kTries; ++i) {
			if (i)
				D::Wait();
			if (D::Replace(temporary, a_target))
				return {};
			error = ::GetLastError();
			if (error == ERROR_NOT_SAME_DEVICE) {
				const auto told = Detail::WriteOver<D>(a_target, temporary, a_bytes);
				if (!told.empty())
					Detail::Remove(temporary);
				return told;
			}
			if (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION && error != ERROR_USER_MAPPED_FILE)
				break;
		}
		Detail::Remove(temporary);
		return Detail::Told("the finished file could not take its place", error);
	}

	/// The content is what a_make returns; its exceptions are told as a reason.
	template <class D = Disk, class Maker>
	[[nodiscard]] std::string Make(const std::filesystem::path& a_target, Maker&& a_make)
	{
		try {
			const std::string bytes = a_make();
			return Replace<D>(a_target, bytes);
		} catch (const std::system_error& e) {
			return FileName::FromSystem(e.what());
		} catch (const std::exception& e) {
			return e.what();
		}
	}

	/// Before a file is read: a copy of the old content is only there while the file is written over, so if it is, that was interrupted.
	inline void FinishInterrupted(const std::filesystem::path& a_target)
	{
		const auto keep = Detail::With(a_target, L".old");
		std::string old, now;
		std::error_code ec;
		if (!std::filesystem::exists(keep, ec) || !Detail::Read(keep, old))
			return;
		// Not when the copy itself is the unfinished one (the file was not touched yet), nor when the file was finished after all.
		std::string whole;
		const auto temporary = Detail::With(a_target, L".tmp");
		const bool here = Detail::Read(a_target, now);
		if (here && ((now.size() > old.size() && now.starts_with(old)) || (Detail::Read(temporary, whole) && whole == now)))
			Detail::Remove(keep);
		else if (Detail::WriteWhole<Disk>(a_target, old).empty())
			Detail::Remove(keep);
		std::filesystem::remove(temporary, ec);
	}
	/// To read a file this one writes.
	[[nodiscard]] inline std::ifstream Open(const std::filesystem::path& a_file)
	{
		FinishInterrupted(a_file);
		return std::ifstream(a_file);
	}

	template <class D = Disk>
	std::string Replace(const std::string&, std::string_view) = delete;
	template <class D = Disk>
	std::string Replace(const char*, std::string_view) = delete;
	template <class D = Disk, class Maker>
	std::string Make(const std::string&, Maker&&) = delete;
	template <class D = Disk, class Maker>
	std::string Make(const char*, Maker&&) = delete;
}
