#pragma once
// (54i) Which thread renders the world (the game's main thread): the read of RE::Main's thread id at the running game's own offset, and the
// check that the value is a live thread of this process before anything uses it. No game type here: tools/world_thread_test.cpp runs it.
//
// The 54g fault: CommonLibSSE-NG built for every runtime lays RE::Main out as VR has it (one base class), so `main->threadID` compiles to
// +0x20, where SE / AE keep the HINSTANCE; its low half (1883308032) was taken as the thread id and every loading-screen path keyed on it
// was refused until the first world frame. SE 1.5.97's WinMain (SkyrimSE.exe +0x5AD884, after GetCurrentThreadId): mov [rdi+28h], eax;
// mov [rdi+18h], <window>; mov [rdi+20h], <instance>.

#include <Windows.h>

#include <cstddef>
#include <cstdint>

namespace Util::WorldThread
{
	inline constexpr std::ptrdiff_t kMainThreadIdFlat = 0x28;  ///< RE::Main::threadID in SE / AE
	inline constexpr std::ptrdiff_t kMainThreadIdVR = 0x20;    ///< in VR (Main.h: every member 8 lower)

	/// The thread SKSE loaded this plugin on (the game's main thread: SKSE loads plugins inside WinMain's start). 0 = not noted.
	inline std::uint32_t g_pluginLoadThread = 0;

	/// A running thread of this process.
	inline bool IsLiveOwnThread(std::uint32_t a_id)
	{
		if (a_id == 0)
			return false;
		const HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, a_id);
		if (!thread)
			return false;
		DWORD exitCode = 0;
		const bool live = GetProcessIdOfThread(thread) == GetCurrentProcessId() && GetExitCodeThread(thread, &exitCode) && exitCode == STILL_ACTIVE;
		CloseHandle(thread);
		return live;
	}

	enum class From : std::uint8_t
	{
		kMainField,   ///< RE::Main::threadID
		kPluginLoad,  ///< the fallback: the thread that loaded the plugin
		kCaller       ///< the last resort (the 54f behaviour; the first world frame corrects it)
	};

	struct Choice
	{
		std::uint32_t id = 0;
		From from = From::kCaller;
	};

	/// The first candidate that is a live thread of this process (a_live), else the caller.
	template <class Live>
	Choice Choose(std::uint32_t a_mainField, std::uint32_t a_pluginLoad, std::uint32_t a_caller, Live&& a_live)
	{
		if (a_live(a_mainField))
			return { a_mainField, From::kMainField };
		if (a_live(a_pluginLoad))
			return { a_pluginLoad, From::kPluginLoad };
		return { a_caller, From::kCaller };
	}
}
