// (54i) Offline check of src/Utils/WorldThread.h: the read of RE::Main's thread id and its validation.
// Build (x64 Native Tools prompt, in the repo): cl /std:c++20 /EHsc /O2 /W4 /WX /nologo /I src tools\world_thread_test.cpp && world_thread_test.exe
#include "Utils/WorldThread.h"

#include <cstdio>
#include <cstring>
#include <thread>

int main()
{
	namespace W = Util::WorldThread;
	int failures = 0, checks = 0;
	const auto check = [&](bool a_ok, const char* a_what) {
		++checks;
		if (!a_ok) {
			++failures;
			std::printf("  FAIL: %s\n", a_what);
		}
	};
	const std::uint32_t self = GetCurrentThreadId();
	// The bytes of RE::Main in SE 1.5.97: window at 18, instance (the exe's base, 64K aligned) at 20, thread id at 28.
	alignas(8) unsigned char main_[0x40]{};
	const std::uint64_t instance = 0x7FF670410000ull;
	std::memcpy(main_ + 0x20, &instance, 8);
	std::memcpy(main_ + 0x28, &self, 4);
	const auto read = [&](std::ptrdiff_t a_offset) {
		std::uint32_t v;
		std::memcpy(&v, main_ + a_offset, 4);
		return v;
	};
	check(read(W::kMainThreadIdFlat) == self, "SE offset reads the thread id");
	check(read(W::kMainThreadIdVR) == 1883308032u, "the VR offset on SE reads the instance's low half, the 54g log's number");
	check(W::IsLiveOwnThread(self), "this thread is live and ours");
	check(!W::IsLiveOwnThread(0), "0 refused");
	check(!W::IsLiveOwnThread(1883308032u), "the 54g value refused");
	// A thread of another process: some thread of the parent shell is unknown here; a started process gives one.
	STARTUPINFOA si{ sizeof(si) };
	PROCESS_INFORMATION pi{};
	char cmd[] = "cmd.exe /c exit";
	if (CreateProcessA(nullptr, cmd, nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
		check(!W::IsLiveOwnThread(pi.dwThreadId), "another process's live thread refused");
		ResumeThread(pi.hThread);
		WaitForSingleObject(pi.hProcess, 5000);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
	} else
		check(false, "could not start the other process");
	// A thread that ended, its handle still open (the id stays valid for OpenThread).
	DWORD ended = 0;
	HANDLE h = CreateThread(nullptr, 0, [](void*) -> DWORD { return 0; }, nullptr, 0, &ended);
	WaitForSingleObject(h, INFINITE);
	check(!W::IsLiveOwnThread(ended), "an ended thread refused");
	CloseHandle(h);
	// From another thread (kDataLoaded comes from the data-loading thread).
	std::uint32_t caller = 0;
	W::Choice good, bad, none;
	std::thread([&] {
		caller = GetCurrentThreadId();
		good = W::Choose(read(0x28), self, caller, &W::IsLiveOwnThread);
		bad = W::Choose(read(0x20), self, caller, &W::IsLiveOwnThread);
		none = W::Choose(0u, 0u, caller, &W::IsLiveOwnThread);
	}).join();
	check(good.id == self && good.from == W::From::kMainField, "a good field is used");
	check(bad.id == self && bad.from == W::From::kPluginLoad, "a bad field falls back to the plugin-load thread");
	check(none.id == caller && none.from == W::From::kCaller, "nothing usable: the caller");
	std::printf("world_thread_test: %d checks, %d failure(s)\n", checks, failures);
	return failures ? 1 : 0;
}
