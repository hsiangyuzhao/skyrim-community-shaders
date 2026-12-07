#pragma once

// (53ae) R1: shared by the Ray Tracing menu files, moved verbatim from RayTracing.cpp.

#include "Features/RayTracing.h"

namespace
{
	/// Red wrapped line: an automatic switch-off or a failure, with its reason.
	void RtErrorLine(const char* a_what, const std::string& a_reason)
	{
		ImGui::PushStyleColor(ImGuiCol_Text, ImVec4{ 1.0f, 0.4f, 0.3f, 1.0f });
		ImGui::TextWrapped("%s: %s", a_what, a_reason.c_str());
		ImGui::PopStyleColor();
	}
}
