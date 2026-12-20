#include "Utils/HistoryRegistry.h"

#include "Globals.h"
#include "State.h"
#ifndef HISTORY_REGISTRY_NO_UI
#	include "Utils/UI.h"
#endif

#include <format>
#include <mutex>

namespace Util::HistoryRegistry
{
	namespace
	{
		struct RowState
		{
			std::uint32_t ranFrame = UINT32_MAX;
			bool droppedThisFrame = false;  ///< any report of the frame said "dropped"
			bool keptThisFrame = false;     ///< any report of the frame said "kept history"
			std::uint32_t lastDropFrame = UINT32_MAX;
			MotionSource lastMotion = MotionSource::kNone;
			bool motionSeen = false;
			bool motionMismatch = false;
			bool motionLogged = false;
			std::uint64_t missed = 0;
		};

		struct Data
		{
			std::mutex lock;
			std::array<RowState, kRowCount> rows{};
			Stats stats;
			std::uint64_t nextMissLog = 1;
		};

		Data& D()
		{
			static Data d;
			return d;
		}

		const char* PolicyName(Policy a_policy)
		{
			switch (a_policy) {
			case Policy::kScreen:
				return "screen";
			case Policy::kScreenFg:
				return "screen+fg";
			case Policy::kWorld:
				return "world";
			default:
				return "none";
			}
		}
	}

	std::string_view MotionName(MotionSource a_source)
	{
		switch (a_source) {
		case MotionSource::kNone:
			return "none";
		case MotionSource::kCamera:
			return "camera";
		case MotionSource::kCameraPlusLastFrameMV:
			return "camera + last frame's MVs";
		case MotionSource::kCameraLastMVLightMotion:
			return "camera + last MVs + light motion";
		case MotionSource::kThisFrameMV:
			return "this frame's MVs";
		case MotionSource::kRTMotionChain:
			return "RTMotion chain";
		case MotionSource::kGameMV:
			return "game MVs";
		default:
			return "?";
		}
	}

	void NoteRan(Row a_row, bool a_dropped)
	{
		const auto index = static_cast<std::size_t>(a_row);
		if (index >= kRowCount)
			return;
		const std::uint32_t frame = ViewHistory::ThisFrame().frame;
		auto& d = D();
		std::scoped_lock l(d.lock);
		auto& r = d.rows[index];
		if (r.ranFrame != frame) {
			r.ranFrame = frame;
			r.droppedThisFrame = false;
			r.keptThisFrame = false;
		}
		(a_dropped ? r.droppedThisFrame : r.keptThisFrame) = true;
		if (a_dropped)
			r.lastDropFrame = frame;
	}

	void NoteMotion(Row a_row, MotionSource a_actual)
	{
		const auto index = static_cast<std::size_t>(a_row);
		if (index >= kRowCount)
			return;
		auto& d = D();
		std::scoped_lock l(d.lock);
		auto& r = d.rows[index];
		r.lastMotion = a_actual;
		r.motionSeen = true;
		const bool mismatch = a_actual != MotionToday(a_row);
		if (mismatch && !r.motionMismatch)
			++d.stats.motionMismatchRows;
		else if (!mismatch && r.motionMismatch)
			--d.stats.motionMismatchRows;
		r.motionMismatch = mismatch;
		if (mismatch && !r.motionLogged) {
			r.motionLogged = true;
			logger::error("[HistoryRegistry] motion self-test: row \"{}\" is registered as \"{}\" but its shader is given \"{}\" (fix the registry row or the site)",
				Get(a_row).name, MotionName(MotionToday(a_row)), MotionName(a_actual));
		}
	}

	void EndFrame(std::uint32_t a_frame, std::uint32_t a_bits)
	{
		auto& d = D();
		std::scoped_lock l(d.lock);
		d.stats.missedLastFrame = 0;
		if (a_frame == UINT32_MAX || (a_bits & (ViewHistory::kScreenMask | ViewHistory::kDlssMask)) == 0u)
			return;
		++d.stats.checkedResets;
		std::string missedRows;
		for (std::size_t i = 0; i < kRowCount; ++i) {
			const auto& info = kRows[i];
			// Screen rows, and DLSS (screen+fg) on the bits of its own mask (it has no render-size reset); world / none rows are not screen histories.
			const std::uint32_t mask = info.policy == Policy::kScreen ? ViewHistory::kScreenMask : info.policy == Policy::kScreenFg ? ViewHistory::kDlssMask : 0u;
			if ((a_bits & mask) == 0u)
				continue;
			auto& r = d.rows[i];
			if (r.ranFrame != a_frame || !r.keptThisFrame)
				continue;
			++r.missed;
			++d.stats.missed;
			++d.stats.missedLastFrame;
			missedRows += missedRows.empty() ? std::string(info.name) : std::format(", {}", info.name);
		}
		if (!missedRows.empty()) {
			d.stats.lastMissed = std::format("frame {}: {}", a_frame, missedRows);
			if (d.stats.missed >= d.nextMissLog) {
				d.nextMissLog = d.stats.missed < 64 ? d.stats.missed + 1 : d.nextMissLog * 2;
				logger::warn("[HistoryRegistry] reset self-test: {} kept its history on a reset frame ({}; {} misses so far; {})", missedRows,
					ViewHistory::BitNames(a_bits), d.stats.missed,
					ViewHistory::Enabled() ? "must be 0 with One Signal for All Effects" : "expected with the old per-feature rules");
			}
		}
	}

	Stats GetStats()
	{
		auto& d = D();
		std::scoped_lock l(d.lock);
		return d.stats;
	}

#ifndef HISTORY_REGISTRY_NO_UI  // (the offline self-test harness builds the logic without ImGui)
	void DrawDiagnostics()
	{
		const Stats st = GetStats();
		const bool oneSignal = ViewHistory::Enabled();
		const std::string reset = std::format("Reset self-test: {} missed resets in {} checked reset frames{}{}", st.missed, st.checkedResets,
			st.lastMissed.empty() ? std::string() : std::format(" (last: {})", st.lastMissed),
			oneSignal ? "" : " - the old per-feature rules are in effect, so misses are expected");
		if (st.missed && oneSignal)
			ImGui::TextColored({ 1.0f, 0.35f, 0.3f, 1.0f }, "%s", reset.c_str());
		else
			ImGui::TextWrapped("%s", reset.c_str());
		if (st.motionMismatchRows)
			ImGui::TextColored({ 1.0f, 0.35f, 0.3f, 1.0f }, "Motion self-test: %u row(s) registered with a motion source their shader is not given (see the log)", st.motionMismatchRows);
		else
			ImGui::TextWrapped("Motion self-test: every row that ran is given the motion source it is registered with.");

		std::array<RowState, kRowCount> rows;
		{
			auto& d = D();
			std::scoped_lock l(d.lock);
			rows = d.rows;
		}
		const std::uint32_t frameNow = ViewHistory::ThisFrame().frame;
		constexpr ImGuiTableFlags kFlags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_ScrollY;
		if (ImGui::BeginTable("history_registry", 6, kFlags, ImVec2(0.0f, ImGui::GetTextLineHeightWithSpacing() * 14.0f))) {
			ImGui::TableSetupScrollFreeze(0, 1);
			ImGui::TableSetupColumn("History");
			ImGui::TableSetupColumn("Policy");
			ImGui::TableSetupColumn("Last reset");
			ImGui::TableSetupColumn("Motion (registered / given)");
			ImGui::TableSetupColumn("Running");
			ImGui::TableSetupColumn("Missed");
			ImGui::TableHeadersRow();
			for (std::size_t i = 0; i < kRowCount; ++i) {
				const auto& info = kRows[i];
				const auto& r = rows[i];
				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(info.name.data(), info.name.data() + info.name.size());
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text("Owner: %.*s. Same-surface test: %.*s. On a reset: %.*s.", static_cast<int>(info.owner.size()), info.owner.data(),
						static_cast<int>(info.tolerance.size()), info.tolerance.data(), static_cast<int>(info.resetBy.size()), info.resetBy.data());
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(PolicyName(info.policy));
				ImGui::TableNextColumn();
				if (r.lastDropFrame == UINT32_MAX || frameNow == UINT32_MAX)
					ImGui::TextUnformatted("-");
				else
					ImGui::Text("%u frames ago", frameNow - r.lastDropFrame);
				ImGui::TableNextColumn();
				const auto today = MotionName(MotionToday(info.id));
				if (r.motionSeen) {
					const auto given = MotionName(r.lastMotion);
					if (r.motionMismatch)
						ImGui::TextColored({ 1.0f, 0.35f, 0.3f, 1.0f }, "%.*s / %.*s", static_cast<int>(today.size()), today.data(), static_cast<int>(given.size()), given.data());
					else
						ImGui::Text("%.*s", static_cast<int>(today.size()), today.data());
				} else {
					ImGui::TextDisabled("%.*s", static_cast<int>(today.size()), today.data());
				}
				ImGui::TableNextColumn();
				if (info.policy == Policy::kNone)
					ImGui::TextDisabled("%s", info.key == Key::kNone ? "no history" : "not ours");
				else if (r.ranFrame != UINT32_MAX && frameNow != UINT32_MAX && frameNow - r.ranFrame <= 1u)
					ImGui::TextUnformatted("yes");
				else if (info.policy == Policy::kWorld)
					ImGui::TextDisabled("world (reset on load)");
				else
					ImGui::TextDisabled("not this frame (off or not reached)");
				ImGui::TableNextColumn();
				ImGui::Text("%llu", static_cast<unsigned long long>(r.missed));
			}
			ImGui::EndTable();
		}
	}
#endif
}
