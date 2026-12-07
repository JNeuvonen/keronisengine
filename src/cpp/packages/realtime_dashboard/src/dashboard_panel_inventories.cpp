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

void Dashboard::render_inventories_panel() {
        begin_pane(PanelSlot::Inventories);

    if (backtest_realtime_view && !is_polling_mode) {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(0.0f, 1.0f, 0.5f, 1.0f), "[LIVE]");
    }

    std::vector<Core::QuoteAsset> qa_sorted;
    std::vector<Core::Inventory> inv_sorted;

    {
        qa_sorted.reserve(current_quote_assets.size());
        for (const auto& [key, qa] : current_quote_assets) {
            qa_sorted.push_back(qa);
        }
        inv_sorted.reserve(current_inventories.size());
        for (const auto& [key, inv] : current_inventories) {
            inv_sorted.push_back(inv);
        }
    }

    std::sort(qa_sorted.begin(), qa_sorted.end(),
              [](const Core::QuoteAsset& a, const Core::QuoteAsset& b) {
                  return a.asset < b.asset;
              });
    std::sort(inv_sorted.begin(), inv_sorted.end(),
              [](const Core::Inventory& a, const Core::Inventory& b) {
                  return a.asset < b.asset;
              });

    // Quote Assets table
    if (!qa_sorted.empty() &&
        ImGui::CollapsingHeader("Quote Assets",
                                ImGuiTreeNodeFlags_DefaultOpen)) {
        if (ImGui::BeginTable("quote_assets_table", 6,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                  ImGuiTableFlags_Resizable)) {
            ImGui::TableSetupColumn("Asset");
            ImGui::TableSetupColumn("Exchange");
            ImGui::TableSetupColumn("Market");
            ImGui::TableSetupColumn("Total");
            ImGui::TableSetupColumn("Used");
            ImGui::TableSetupColumn("Free");
            ImGui::TableHeadersRow();

            for (const auto& qa : qa_sorted) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%s", qa.asset.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%s", qa.exchange_name.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%s", qa.market_type.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%.4f", qa.quantity.toDouble());
                ImGui::TableNextColumn();
                ImGui::Text("%.4f", qa.used.toDouble());
                ImGui::TableNextColumn();
                double free_val = qa.free.toDouble();
                ImGui::TextColored(ImVec4(0.2f, 0.9f, 0.2f, 1.0f), "%.4f",
                                   free_val);
            }
            ImGui::EndTable();
        }
    }

    // Inventories table
    if (!inv_sorted.empty() &&
        ImGui::CollapsingHeader("Inventories",
                                ImGuiTreeNodeFlags_DefaultOpen)) {
        if (ImGui::BeginTable("inventories_table", 7,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                  ImGuiTableFlags_Resizable)) {
            ImGui::TableSetupColumn("Asset");
            ImGui::TableSetupColumn("Exchange");
            ImGui::TableSetupColumn("Market");
            ImGui::TableSetupColumn("Total");
            ImGui::TableSetupColumn("Used");
            ImGui::TableSetupColumn("Free");
            ImGui::TableSetupColumn("Debt");
            ImGui::TableHeadersRow();

            for (const auto& inv : inv_sorted) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%s", inv.asset.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%s", inv.exchange_name.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%s", inv.market_type.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%.4f", inv.total.toDouble());
                ImGui::TableNextColumn();
                ImGui::Text("%.4f", inv.used.toDouble());
                ImGui::TableNextColumn();
                double free_val = inv.free.toDouble();
                ImGui::TextColored(ImVec4(0.2f, 0.9f, 0.2f, 1.0f), "%.4f",
                                   free_val);
                ImGui::TableNextColumn();
                double debt_val = inv.debt.toDouble();
                if (debt_val > 0.0) {
                    ImGui::TextColored(ImVec4(0.9f, 0.2f, 0.2f, 1.0f), "%.4f",
                                       debt_val);
                } else {
                    ImGui::Text("%.4f", debt_val);
                }
            }
            ImGui::EndTable();
        }
    }

    if (qa_sorted.empty() && inv_sorted.empty()) {
        ImGui::TextDisabled("No inventory data available");
    }

    end_pane();
}

}  // namespace Charting
