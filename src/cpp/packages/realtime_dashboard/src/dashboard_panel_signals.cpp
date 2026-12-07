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

void Dashboard::render_signals_panel() {

        begin_pane(PanelSlot::Signals);

    if (backtest_realtime_view && !is_polling_mode) {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(0.0f, 1.0f, 0.5f, 1.0f), "[LIVE]");
    }

    if (current_signals.empty()) {
        ImGui::Text("No signals");
        end_pane();
        return;
    }

    std::set<long long> signal_strategy_ids;
    for (const auto& sig : current_signals) {
        signal_strategy_ids.insert(sig.strategy_id);
    }
    const std::string filter_preview =
        signals_strategy_filter_ < 0
            ? std::string("All strategies")
            : "Strategy " + std::to_string(signals_strategy_filter_);
    if (ImGui::BeginCombo("Strategy##signals_filter",
                          filter_preview.c_str())) {
        if (ImGui::Selectable("All strategies", signals_strategy_filter_ < 0)) {
            signals_strategy_filter_ = -1;
        }
        for (const long long id : signal_strategy_ids) {
            const std::string label = "Strategy " + std::to_string(id);
            if (ImGui::Selectable(label.c_str(),
                                  signals_strategy_filter_ == id)) {
                signals_strategy_filter_ = id;
            }
        }
        ImGui::EndCombo();
    }

    // In polling mode, only show signals from the last 2 seconds
    auto sorted_signals = current_signals;
    if (signals_strategy_filter_ >= 0) {
        const long long filter_id = signals_strategy_filter_;
        std::erase_if(sorted_signals, [filter_id](const Core::Signal& s) {
            return s.strategy_id != filter_id;
        });
    }
    if (is_polling_mode) {
        long long now_ms = DatetimeUtils::get_current_time_ms();
        constexpr long long signal_freshness_ms = 2000;
        sorted_signals.erase(
            std::remove_if(
                sorted_signals.begin(), sorted_signals.end(),
                [now_ms, signal_freshness_ms](const Core::Signal& s) {
                    return (now_ms - s.event_time_ms) > signal_freshness_ms;
                }),
            sorted_signals.end());
    }

    if (sorted_signals.empty()) {
        ImGui::Text("No recent signals (last 2s)");
        end_pane();
        return;
    }

    // Sort by symbol for stable display
    std::sort(sorted_signals.begin(), sorted_signals.end(),
              [](const Core::Signal& a, const Core::Signal& b) {
                  return a.symbol < b.symbol;
              });

    if (ImGui::BeginTable("SignalsTable", 6,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_Resizable |
                              ImGuiTableFlags_ScrollY)) {
        ImGui::TableSetupColumn("Symbol");
        ImGui::TableSetupColumn("Strength");
        ImGui::TableSetupColumn("Prediction");
        ImGui::TableSetupColumn("Price");
        ImGui::TableSetupColumn("Event Time");
        ImGui::TableSetupColumn("Strategy ID");
        ImGui::TableHeadersRow();

        for (const auto& sig : sorted_signals) {
            ImGui::TableNextRow();

            // Symbol
            ImGui::TableSetColumnIndex(0);
            ImGui::Text("%s", sig.symbol.c_str());

            // Strength (colored)
            ImGui::TableSetColumnIndex(1);
            double strength = sig.signal_strength.toDouble();
            if (strength > 0) {
                ImGui::PushStyleColor(ImGuiCol_Text,
                                      ImVec4(0.2f, 0.9f, 0.2f, 1.0f));
            } else if (strength < 0) {
                ImGui::PushStyleColor(ImGuiCol_Text,
                                      ImVec4(0.9f, 0.2f, 0.2f, 1.0f));
            } else {
                ImGui::PushStyleColor(ImGuiCol_Text,
                                      ImVec4(0.6f, 0.6f, 0.6f, 1.0f));
            }
            ImGui::Text("%.6f", strength);
            ImGui::PopStyleColor();

            // Prediction
            ImGui::TableSetColumnIndex(2);
            ImGui::Text("%.6f", sig.prediction);

            // Price
            ImGui::TableSetColumnIndex(3);
            ImGui::Text("%.4f", sig.price);

            // Event Time
            ImGui::TableSetColumnIndex(4);
            time_t event_time_sec = sig.event_time_ms / 1000;
            char time_buffer[32];
            struct tm* timeinfo = gmtime(&event_time_sec);
            strftime(time_buffer, sizeof(time_buffer), "%Y-%m-%d %H:%M:%S",
                     timeinfo);
            ImGui::Text("%s", time_buffer);

            // Strategy ID
            ImGui::TableSetColumnIndex(5);
            ImGui::Text("%lld", sig.strategy_id);

            // Tooltip with kv_cache contents
            if (!sig.kv_cache.empty() && ImGui::IsItemHovered()) {
                ImGui::BeginTooltip();
                ImGui::Text("kv_cache:");
                for (const auto& [key, value] : sig.kv_cache) {
                    ImGui::Text("  %s: %.6f", key.c_str(), value);
                }
                ImGui::EndTooltip();
            }
        }

        ImGui::EndTable();
    }

    end_pane();
}

}  // namespace Charting
