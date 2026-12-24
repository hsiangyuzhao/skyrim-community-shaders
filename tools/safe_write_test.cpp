// Offline proof of src/Utils/SafeWrite.h: what the user keeps is never half written. Works in a folder of its own under the temp folder.
//  A  the bytes are those the old code wrote, for every way it wrote JSON, on made-up content and on the files given as arguments
//  B  a byte that is not UTF-8, a disk that stops anywhere, a reader that holds the file, a read-only file, an exception on the way:
//     the old file is the same byte for byte, the reason is told, nothing is left behind; a file held for a moment is written after all
//  C  the target on another drive than new files: written over with the old content kept, put back when that fails, and after a crash anywhere
//  D  names (src/Utils/FileName.h), through every place that saves, lists and reads by a name (presets, themes, PBR records): Chinese of odd and even
//     length, Japanese, signs outside the system's code page, bytes that are not UTF-8, too long, characters and names Windows does not allow
// Build (x64 Native Tools prompt, in the repo): cl /std:c++20 /EHsc /O2 /W4 /WX /nologo /I src /external:I build\ALL\vcpkg_installed\x64-windows-static-md\include /external:W0 tools\safe_write_test.cpp && safe_write_test.exe
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include "Utils/SafeWrite.h"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <iomanip>
#include <thread>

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
	static bool Replace(const fs::path&, const fs::path&)
	{
		::SetLastError(ERROR_INVALID_PARAMETER);
		return false;
	}
};
static int g_held = 0;  // how often the file is still held
struct Held : SW::Disk
{
	static bool Replace(const fs::path& a_from, const fs::path& a_to)
	{
		if (g_held-- > 0) {
			::SetLastError(ERROR_SHARING_VIOLATION);
			return false;
		}
		return SW::Disk::Replace(a_from, a_to);
	}
	static void Wait() {}
};
static std::size_t g_total = 0;  // bytes taken before the disk stops, over all files
struct OtherDrive : SW::Disk
{
	static bool Replace(const fs::path&, const fs::path&)
	{
		::SetLastError(ERROR_NOT_SAME_DEVICE);
		return false;
	}
	static bool Write(HANDLE a_file, const char* a_bytes, DWORD a_size, DWORD& o_written)
	{
		const auto size = static_cast<DWORD>(std::min<std::size_t>(a_size, g_total));
		g_total -= size;
		const bool ok = SW::Disk::Write(a_file, a_bytes, size, o_written);
		::SetLastError(ERROR_DISK_FULL);
		return ok && size == a_size;
	}
};

static void AnotherDrive(const fs::path& a_folder)
{
	const auto target = a_folder / "settings.json", keep = a_folder / "settings.json.old", temporary = a_folder / "settings.json.tmp";
	const std::string before(1000, 'a'), after(3000, 'b');
	const auto put = [](const fs::path& a_file, const std::string& a_bytes) { std::ofstream(a_file, std::ios::binary | std::ios::trunc) << a_bytes; };
	g_total = SIZE_MAX;
	put(target, before);
	CHECK(SW::Replace<OtherDrive>(target, after).empty() && Read(target) == after && Files(a_folder) == 1);
	// The disk stops: in the temporary file, in the copy of the old one, in the file itself.
	for (const std::size_t room : { 0u, 2999u, 3000u, 3999u, 4000u, 4001u, 6999u }) {
		put(target, before);
		g_total = room;
		const auto error = SW::Replace<OtherDrive>(target, after);
		CHECK(!error.empty() && Read(target) == before && Files(a_folder) == 1);
	}
	// The program ends at any point of it. What is there: the whole new content in .tmp; the copy, unfinished or whole; the file, old, cut or new.
	const auto finished = [&](const std::string& a_expected) {
		SW::FinishInterrupted(target);
		CHECK(Read(target) == a_expected && Files(a_folder) == 1);
	};
	for (const std::size_t cut : { 0u, 1u, 999u }) {
		put(target, before), put(temporary, after), put(keep, before.substr(0, cut));
		SW::FinishInterrupted(target);
		CHECK(Read(target) == before && !fs::exists(keep));
		fs::remove(temporary);
	}
	put(target, before), put(temporary, after), put(keep, before);
	finished(before);
	for (const std::size_t cut : { 0u, 1u, 2999u }) {
		put(target, after.substr(0, cut)), put(temporary, after), put(keep, before);
		finished(before);
	}
	put(target, after), put(temporary, after), put(keep, before);
	SW::FinishInterrupted(target);
	CHECK(Read(target) == after && !fs::exists(keep));
	fs::remove(temporary);
	SW::FinishInterrupted(target);  // nothing to do
	CHECK(Read(target) == after && Files(a_folder) == 1);
	fs::remove(target);
}

static void Names(const fs::path& a_folder)
{
	namespace FN = Util::FileName;
	std::string longest, longer;
	for (int i = 0; i < 400; ++i)
		longest += "\xE5\xA4\x9C";
	longer = longest + "x";
	const std::vector<std::string> names = { "HDR native", "N0bocly Real HDR", "a.b", "\xE5\xA4\x9C", "\xE5\xA4\x9C\xE6\x99\x9A", "\xE5\xA4\x9C\xE6\x99\x9A\xE5\xA5\xBD", "\xE3\x81\x93\xE3\x82\x93\xE3\x81\xB0\xE3\x82\x93\xE3\x81\xAF", "\xED\x95\x9C", "\xF0\x9F\x94\xA5", "caf\xC3\xA9",
		"\xFF", "a\x92z", "\xE5\xA4", longest, longer, std::string(500, 'n'), "a/b", "..\\..\\up", "c:x", "what?*\"<>|", "tab\there", "ends.", "ends ", ".", "..", "...", " ", "", "CON", "con", "nul.txt", "COM1", "LPT9.x", "preset.json", "PRESET.JSON", ".json" };
	for (const auto& name : names) {
		std::string error = "threw";
		fs::path file, again;
		std::vector<fs::path> listed;
		std::string shown;
		try {
			const json content = { { "preset_name", name }, { "kept", 7 } };
			file = FN::JsonFor(a_folder, name);  // to save (PostProcessing, ThemeManager, TruePBR)
			error = SW::Make(file, [&] { return SW::AsText(SW::Dump(content, 4)); });
			listed = FN::JsonIn(a_folder);  // to list
			if (listed.size() == 1)
				shown = FN::NameOf(listed[0]);
			again = FN::JsonFor(a_folder, shown);  // to read what was chosen from the list
		} catch (const std::exception& e) {
			error = std::string("threw: ") + e.what();
		}
		const bool ok = error.empty() && listed.size() == 1 && file.parent_path() == a_folder && again == file && FN::JsonFor(a_folder, name) == file;
		if (!ok)
			std::printf("  name of %d bytes '%.40s': %s\n", static_cast<int>(name.size()), name.c_str(), error.c_str());
		CHECK(ok);
		auto in = SW::Open(again);
		CHECK(json::parse(in, nullptr, false).value("kept", 0) == 7);
		in.close();
		// What is shown can be shown and saved, and names the same file when it is given again.
		CHECK(FN::TextOf(FN::PathFrom(shown)) == shown && FN::StemFor(shown) == file.stem().wstring());
		(void)json(shown).dump();
		if (!listed.empty())
			fs::remove(listed[0]);
	}
	// A name a file can have is the file's name.
	for (const char* name : { "HDR native", "a.b", "\xE5\xA4\x9C\xE6\x99\x9A\xE5\xA5\xBD", "\xF0\x9F\x94\xA5" })
		CHECK(FN::TextOf(FN::JsonFor("x", name)) == std::string("x\\") + name + ".json");
	CHECK(FN::StemFor(longest) != FN::StemFor(longer) && FN::StemFor(longest).size() <= FN::kLongest);
	// Older Windows take these for the devices, and drop the end of the others.
	CHECK(FN::StemFor("CON") == L"_CON" && FN::StemFor("nul.txt") == L"_nul.txt" && FN::StemFor("com1") == L"_com1" && FN::StemFor("COM") == L"COM" && FN::StemFor("console") == L"console");
	CHECK(FN::StemFor("ends.") == L"ends_" && FN::StemFor("ends ") == L"ends_");
	CHECK(FN::JsonIn(a_folder / "nowhere").empty());
	CHECK(!FN::FromSystem("\xD6\xD0\xCE\xC4").empty());
	(void)json(FN::FromSystem(std::system_category().message(ERROR_ACCESS_DENIED))).dump();  // the system's own words can be shown
}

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
	g_held = SW::kTries;
	untouched(SW::Replace<Held>(target, after));
	g_held = SW::kTries - 1;
	CHECK(SW::Replace<Held>(target, after).empty() && Read(target) == after && Files(a_folder) == 1);
	reset();
	untouched(SW::Make(target, []() -> std::string { throw std::runtime_error("half way"); }));
	{
		const HANDLE held = ::CreateFileW(target.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
		untouched(SW::Replace(target, after));
		::CloseHandle(held);
	}
	{
		// Held for a tenth of a second by someone else, with the real calls.
		const HANDLE held = ::CreateFileW(target.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
		std::thread release([held] {
			::Sleep(100);
			::CloseHandle(held);
		});
		CHECK(SW::Replace(target, after).empty() && Read(target) == after && Files(a_folder) == 1);
		release.join();
		reset();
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
	fs::remove(folder / "settings.json");
	AnotherDrive(folder);
	Names(folder);
	fs::remove_all(folder);
	std::printf("%d of %d given files come out byte for byte; %d checks, %d failed\n", real, argc - 1, g_checks, g_failed);
	return g_failed ? 1 : 0;
}
