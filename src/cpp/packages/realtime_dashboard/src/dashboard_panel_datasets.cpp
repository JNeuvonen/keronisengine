#ifdef __APPLE__
#define GL_SILENCE_DEPRECATION
#endif

#include "realtime_dashboard/dashboard.h"

#include "realtime_dashboard/dashboard_format.h"
#include "realtime_dashboard/dashboard_layout.h"

#include <GLFW/glfw3.h>

#include <algorithm>
#include <cinttypes>
#include <map>
#include <set>
#include <thread>

#include "datetime_utils.h"
#include "imgui.h"
#include "market_data/dataset_manager.h"
#include "imgui_impl_glfw.h"
#include "imgui_impl_opengl3.h"
#include "implot.h"
#include "market_making/backtest_state.h"
#include "market_making/engine.h"

namespace Charting {

void Dashboard::render_datasets_panel() {

        begin_pane(PanelSlot::Datasets);

    static char dataset_filter[64] = "";
    static std::string exchange_filter = "All";
    static std::string bar_kind_filter = "All";

    ImGui::InputText("Filter (exchange:market:symbol:bar)", dataset_filter,
                     sizeof(dataset_filter));
    ImGui::SameLine();
    if (ImGui::Button("Clear##datasets_filter")) {
        dataset_filter[0] = '\0';
        exchange_filter = "All";
        bar_kind_filter = "All";
    }

    std::set<std::string> exchanges;
    std::set<std::string> bar_kinds;
    for (const auto& summary : dataset_summaries) {
        exchanges.insert(summary.exchange_name);
        bar_kinds.insert(summary.bar_kind);
    }

    auto render_combo = [](const char* label, std::string& selected,
                           const std::set<std::string>& options) {
        if (!ImGui::BeginCombo(label, selected.c_str())) return;
        if (ImGui::Selectable("All", selected == "All")) selected = "All";
        for (const auto& option : options) {
            if (ImGui::Selectable(option.c_str(), selected == option)) {
                selected = option;
            }
        }
        ImGui::EndCombo();
    };
    render_combo("Exchange", exchange_filter, exchanges);
    ImGui::SameLine();
    render_combo("Bar kind", bar_kind_filter, bar_kinds);

    const std::string needle = Format::to_lower(dataset_filter);
    std::vector<size_t> visible;
    visible.reserve(dataset_summaries.size());
    for (size_t i = 0; i < dataset_summaries.size(); i++) {
        const auto& summary = dataset_summaries[i];
        if (exchange_filter != "All" && summary.exchange_name != exchange_filter)
            continue;
        if (bar_kind_filter != "All" && summary.bar_kind != bar_kind_filter)
            continue;
        if (!needle.empty() &&
            Format::to_lower(summary.display_key).find(needle) ==
                std::string::npos)
            continue;
        visible.push_back(i);
    }

    ImGui::Text("%zu / %zu datasets", visible.size(),
                dataset_summaries.size());
    ImGui::SameLine(0.0f, 24.0f);
    ImGui::TextColored(
        dataset_init_done_count_ == dataset_summaries.size() ? Palette::ok
                                                             : Palette::warn,
        "%zu / %zu init sync done", dataset_init_done_count_,
        dataset_summaries.size());

    if (dataset_summaries.empty()) {
        ImGui::TextDisabled("No datasets registered");
        end_pane();
        return;
    }

    const long long now_ms = DatetimeUtils::get_current_time_ms();

    if (ImGui::BeginTable("datasets_table", 8,
                          ImGuiTableFlags_Borders |
                              ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_ScrollY |
                              ImGuiTableFlags_Resizable)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Dataset");
        ImGui::TableSetupColumn("Symbol");
        ImGui::TableSetupColumn("Kind");
        ImGui::TableSetupColumn("Interval");
        ImGui::TableSetupColumn("Bars");
        ImGui::TableSetupColumn("First bar (UTC)");
        ImGui::TableSetupColumn("Last bar (UTC)");
        ImGui::TableSetupColumn("Age");
        ImGui::TableHeadersRow();

        // Clipper so a 12k-symbol universe costs only the visible rows.
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(visible.size()));
        while (clipper.Step()) {
            for (int row = clipper.DisplayStart; row < clipper.DisplayEnd;
                 row++) {
                const auto& summary = dataset_summaries[visible[row]];
                ImGui::TableNextRow();

                ImGui::TableSetColumnIndex(0);
                ImGui::TextUnformatted(summary.display_key.c_str());
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("%s", summary.identifier.c_str());
                }

                ImGui::TableSetColumnIndex(1);
                ImGui::TextUnformatted(summary.symbol.c_str());

                ImGui::TableSetColumnIndex(2);
                ImGui::TextUnformatted(summary.bar_kind.c_str());

                ImGui::TableSetColumnIndex(3);
                ImGui::TextUnformatted(
                    Format::interval_ms(summary.interval_ms).c_str());

                ImGui::TableSetColumnIndex(4);
                if (summary.kline_count == 0 && !summary.init_fetch_done) {
                    ImGui::TextColored(ImVec4(0.7f, 0.7f, 0.7f, 1.0f),
                                       "fetching");
                } else {
                    ImGui::Text("%zu", summary.kline_count);
                }

                ImGui::TableSetColumnIndex(5);
                ImGui::TextUnformatted(
                    Format::utc_ms(summary.first_bar_open_time_ms).c_str());

                ImGui::TableSetColumnIndex(6);
                ImGui::TextUnformatted(
                    Format::utc_ms(summary.last_bar_open_time_ms).c_str());

                ImGui::TableSetColumnIndex(7);
                if (summary.last_bar_close_time_ms <= 0) {
                    ImGui::TextDisabled("-");
                    continue;
                }
                const long long age_ms =
                    now_ms - summary.last_bar_close_time_ms;
                // Colour is a hint, not an alarm: an equity dataset is
                // legitimately stale whenever its session is closed.
                ImVec4 color(0.4f, 0.9f, 0.4f, 1.0f);
                if (summary.interval_ms > 0 &&
                    age_ms > summary.interval_ms * 10) {
                    color = ImVec4(0.9f, 0.4f, 0.4f, 1.0f);
                } else if (summary.interval_ms > 0 &&
                           age_ms > summary.interval_ms * 2) {
                    color = ImVec4(0.9f, 0.8f, 0.3f, 1.0f);
                }
                ImGui::TextColored(color, "%s", Format::age_ms(age_ms).c_str());
            }
        }
        ImGui::EndTable();
    }

    end_pane();
}

}  // namespace Charting
