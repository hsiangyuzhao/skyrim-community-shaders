// Offline proof of src/Utils/SafeWrite.h: what the user keeps is never half written. Works in a folder of its own under the temp folder.
//  A  the bytes are those the old code wrote, for every way it wrote JSON, on made-up content and on the files given as arguments
//  B  a byte that is not UTF-8, a disk that stops anywhere, a reader that holds the file, a read-only file, an exception on the way:
//     the old file is the same byte for byte, the reason is told, nothing is left behind
// Build (x64 Native Tools prompt, in the repo): cl /std:c++20 /EHsc /O2 /W4 /WX /nologo /I src /external:I build\ALL\vcpkg_installed\x64-windows-static-md\include /external:W0 tools\safe_write_test.cpp && safe_write_test.exe
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include "Utils/SafeWrite.h"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <iomanip>

using nlohmann::json;
namespace SW = Util::SafeWrite;
namespace fs = std::filesystem;

static int g_failed = 0, g_checks = 0;
#define CHECK(x)                                                     \
	do {                                                             \
		++g_checks;                                                  \
		if (!(x)) {                                                  \
			++g_failed;                                              \
			std::printf("FAILED %s:%d  %s\n", __FILE__, __LINE__, #x); \
		}                                                            \
	} while (false)

static std::string Read(const fs::path& a_path)
{
	std::ifstream in(a_path, std::ios::binary);
	return { std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
}
static std::size_t Files(const fs::path& a_folder) { return static_cast<std::size_t>(std::distance(fs::directory_iterator(a_folder), fs::directory_iterator())); }

/// The six ways the old code wrote (State::Save, SaveTheme, presets and PBR, themes, the test state, A/B slots).
static void SameBytes(const json& j, const fs::path& a_folder)
{
	const auto old = a_folder / "old.json", now = a_folder / "now.json";
	const auto compare = [&](auto&& a_old, auto&& a_new) {
		{
			std::ofstream o{ old.string() };
			a_old(o);
		}
		CHECK(SW::Make(now, a_new).empty());
		CHECK(Read(old) == Read(now) && fs::file_size(now) > 0);
	};
	compare([&](auto& o) { o << j.dump(1); }, [&] { return SW::AsText(SW::Dump(j, 1)); });
	compare([&](auto& o) { o << std::setw(4) << j << std::endl; }, [&] { return SW::AsText(SW::Dump(j, 4) + "\n"); });
	compare([&](auto& o) { o << std::setw(4) << j; }, [&] { return SW::AsText(SW::Dump(j, 4)); });
	compare([&](auto& o) { o << j.dump(4); }, [&] { return SW::AsText(SW::Dump(j, 4)); });
	compare([&](auto& o) { o << j.dump(2); }, [&] { return SW::AsText(SW::Dump(j, 2)); });
	compare([&](auto& o) { o << j.dump(); }, [&] { return SW::Dump(j); });
	fs::remove(old);
	fs::remove(now);
}

static std::size_t g_room = 0;  // bytes the failing disk still takes
struct Full : SW::Disk
{
	static bool Write(HANDLE a_file, const char* a_bytes, DWORD a_size, DWORD& o_written)
	{
		const auto size = static_cast<DWORD>(std::min<std::size_t>(a_size, g_room));
		g_room -= size;
		const bool ok = SW::Disk::Write(a_file, a_bytes, size, o_written);
		::SetLastError(ERROR_DISK_FULL);
		return ok && size == a_size;
	}
};
struct Lying : SW::Disk  // says all is well and drops the end
{
	static bool Write(HANDLE a_file, const char* a_bytes, DWORD a_size, DWORD& o_written)
	{
		const bool ok = SW::Disk::Write(a_file, a_bytes, a_size - 1, o_written);
		o_written = a_size;
		return ok;
	}
};
struct NoMove : SW::Disk
{
	static bool Replace(const fs::path&, const fs::path&) { return false; }
};

static void Failures(const fs::path& a_folder)
{
	const auto target = a_folder / "settings.json";
	const std::string before = "{\r\n \"kept\": 1\r\n}";
	const std::string after(3u << 20, 'x');  // three writes
	const auto reset = [&] { std::ofstream(target, std::ios::binary | std::ios::trunc) << before; };
	const auto untouched = [&](const std::string& a_error) {
		CHECK(!a_error.empty());
		CHECK(Read(target) == before);
		CHECK(Files(a_folder) == 1);
	};
	reset();
	for (const std::size_t room : { std::size_t(0), std::size_t(1), std::size_t(1u << 20), std::size_t(2500000), after.size() - 1 }) {
		g_room = room;
		untouched(SW::Replace<Full>(target, after));
	}
	untouched(SW::Replace<Lying>(target, after));
	untouched(SW::Replace<NoMove>(target, after));
	untouched(SW::Make(target, []() -> std::string { throw std::runtime_error("half way"); }));
	{
		const HANDLE held = ::CreateFileW(target.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
		untouched(SW::Replace(target, after));
		::CloseHandle(held);
	}
	::SetFileAttributesW(target.c_str(), FILE_ATTRIBUTE_READONLY);
	untouched(SW::Replace(target, after));
	::SetFileAttributesW(target.c_str(), FILE_ATTRIBUTE_NORMAL);
	{
		auto blocked = target;
		blocked += L".tmp";
		fs::create_directory(blocked);
		CHECK(!SW::Replace(target, after).empty() && Read(target) == before);
		fs::remove(blocked);
	}
	CHECK(!SW::Replace(a_folder / "nowhere" / "settings.json", after).empty());

	// A place name in the system's code page: the strict way threw after the file was emptied.
	const json bad = { { "place", "Sovngarde\x92s Hall" }, { "kept", 1 } };
	bool threw = false;
	try {
		(void)bad.dump(1);
	} catch (const std::exception&) {
		threw = true;
	}
	CHECK(threw);
	CHECK(SW::Make(target, [&] { return SW::AsText(SW::Dump(bad, 1)); }).empty());
	const json back = json::parse(Read(target));
	CHECK(back["kept"] == 1 && back["place"] == "Sovngarde\xEF\xBF\xBDs Hall");
	CHECK(SW::Replace(target, after).empty() && Read(target) == after && Files(a_folder) == 1);
	CHECK(SW::Replace(target, "").empty() && Read(target).empty());
}

int main(int argc, char** argv)
{
	const auto folder = fs::temp_directory_path() / ("safe_write_test_" + std::to_string(::GetCurrentProcessId()));
	fs::create_directories(folder);
	SameBytes({ { "a", { 1, 2.5, 1e-7, 0.1f, true, nullptr } }, { "b", "line\nbreak \xE4\xB8\xAD" }, { "empty", json::object() }, { "list", json::array() } }, folder);
	int real = 0;
	for (int i = 1; i < argc; ++i) {
		const json j = json::parse(Read(fs::path(argv[i])), nullptr, false);
		CHECK(!j.is_discarded());
		SameBytes(j, folder);
		// What the old code wrote to the user's own file comes out again.
		if (const std::string bytes = Read(fs::path(argv[i])); bytes == SW::AsText(SW::Dump(j, 1)) || bytes == SW::AsText(SW::Dump(j, 4) + "\n") || bytes == SW::Dump(j))
			++real;
		else
			std::printf("  (written another way: %s)\n", argv[i]);
	}
	CHECK(Files(folder) == 0);
	Failures(folder);
	fs::remove_all(folder);
	std::printf("%d of %d given files come out byte for byte; %d checks, %d failed\n", real, argc - 1, g_checks, g_failed);
	return g_failed ? 1 : 0;
}
