#include "Utils/OnScreenMessage.h"

#include "Menu.h"
#include "Utils/Screenshot.h"

#include <deque>
#include <imgui.h>
#include <mutex>

namespace Util::OnScreenMessage
{
	namespace
	{
		constexpr size_t kMaxMessages = 4;
		constexpr float kDoneSeconds = 5.0f;
		constexpr float kErrorSeconds = 10.0f;
		constexpr float kFadeSeconds = 0.4f;
		constexpr float kTop = 0.14f;  // of the screen height: below the compass

		struct Message
		{
			std::string text;
			Kind kind;
			float left;  // seconds still to be drawn
		};

		std::mutex g_mutex;
		std::deque<Message> g_messages;
	}

	void Show(std::string a_text, Kind a_kind)
	{
		if (a_kind == Kind::Error)
			logger::warn("[Message] {}", a_text);
		else
			logger::info("[Message] {}", a_text);
		std::scoped_lock lk(g_mutex);
		std::erase_if(g_messages, [](const Message& a_m) { return a_m.kind == Kind::Progress; });
		g_messages.push_back({ std::move(a_text), a_kind, a_kind == Kind::Error ? kErrorSeconds : kDoneSeconds });
		while (g_messages.size() > kMaxMessages)
			g_messages.pop_front();
	}

	void Clear()
	{
		std::scoped_lock lk(g_mutex);
		g_messages.clear();
	}

	bool WantsFrame()
	{
		if (Screenshot::CapturePending())
			return false;
		std::scoped_lock lk(g_mutex);
		return !g_messages.empty();
	}

	void Draw()
	{
		// Asked again here: "Take one" in the menu may have queued a screenshot of this very frame.
		if (Screenshot::CapturePending())
			return;
		std::scoped_lock lk(g_mutex);
		if (g_messages.empty())
			return;

		const ImGuiIO& io = ImGui::GetIO();
		const auto& palette = Menu::GetSingleton()->GetTheme().StatusPalette;
		auto* draw = ImGui::GetForegroundDrawList();
		ImFont* font = ImGui::GetFont();
		const float size = std::max(ImGui::GetFontSize() * 1.15f, io.DisplaySize.y / 60.0f);
		const ImVec2 pad(size * 0.8f, size * 0.45f);
		const float wrap = io.DisplaySize.x * 0.6f;
		float y = io.DisplaySize.y * kTop;

		for (auto& m : g_messages) {
			const float alpha = std::clamp(m.left / kFadeSeconds, 0.0f, 1.0f);
			const ImVec2 text = font->CalcTextSizeA(size, FLT_MAX, wrap, m.text.c_str());
			const ImVec2 min(std::floor((io.DisplaySize.x - text.x) * 0.5f - pad.x), std::floor(y));
			const ImVec2 max(min.x + text.x + pad.x * 2.0f, min.y + text.y + pad.y * 2.0f);
			const ImVec4 accent = m.kind == Kind::Error ? palette.Error : (m.kind == Kind::Done ? palette.SuccessColor : ImVec4(0.8f, 0.8f, 0.8f, 1.0f));
			draw->AddRectFilled(min, max, ImGui::GetColorU32(ImVec4(0.04f, 0.04f, 0.05f, 0.88f * alpha)), size * 0.25f);
			draw->AddRectFilled(min, ImVec2(min.x + size * 0.2f, max.y), ImGui::GetColorU32(ImVec4(accent.x, accent.y, accent.z, alpha)), size * 0.25f);
			draw->AddText(font, size, ImVec2(min.x + pad.x, min.y + pad.y), ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, alpha)), m.text.c_str(), nullptr, wrap);
			y = max.y + size * 0.3f;
			m.left -= std::min(io.DeltaTime, 0.1f);  // a long frame must not eat the message
		}
		std::erase_if(g_messages, [](const Message& a_m) { return a_m.left <= 0.0f; });
	}
}
