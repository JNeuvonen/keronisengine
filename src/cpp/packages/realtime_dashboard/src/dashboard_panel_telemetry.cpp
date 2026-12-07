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

void Dashboard::render_strategy_telemetry(
    const Core::StrategyTelemetryEvent& tel) {
    long long now_ms = DatetimeUtils::get_current_time_ms();

    ImGui::Text("Timestamp: %" PRIu64 " us", tel.timestamp_us);
    ImGui::Separator();

    // ── Signals ─────────────────────────────────────────────────────────
    if (!tel.signals.empty() &&
        ImGui::CollapsingHeader("Signals",
                                ImGuiTreeNodeFlags_DefaultOpen)) {
        if (ImGui::BeginTable("TelSignals", 5,
                              ImGuiTableFlags_Borders |
                                  ImGuiTableFlags_RowBg |
                                  ImGuiTableFlags_Resizable)) {
            ImGui::TableSetupColumn("Symbol");
            ImGui::TableSetupColumn("Strength");
            ImGui::TableSetupColumn("Prediction");
            ImGui::TableSetupColumn("Price");
            ImGui::TableSetupColumn("Strategy ID");
            ImGui::TableHeadersRow();

            for (const auto& sig : tel.signals) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::Text("%s", sig.symbol.c_str());
                ImGui::TableSetColumnIndex(1);
                double strength = sig.signal_strength.toDouble();
                if (strength > 0)
                    ImGui::PushStyleColor(ImGuiCol_Text,
                                          ImVec4(0.4f, 1.0f, 0.4f, 1.0f));
                else if (strength < 0)
                    ImGui::PushStyleColor(ImGuiCol_Text,
                                          ImVec4(1.0f, 0.4f, 0.4f, 1.0f));
                else
                    ImGui::PushStyleColor(ImGuiCol_Text,
                                          ImVec4(0.6f, 0.6f, 0.6f, 1.0f));
                ImGui::Text("%.6f", strength);
                ImGui::PopStyleColor();
                ImGui::TableSetColumnIndex(2);
                ImGui::Text("%.6f", static_cast<double>(sig.prediction));
                ImGui::TableSetColumnIndex(3);
                ImGui::Text("%.4f", sig.price);
                ImGui::TableSetColumnIndex(4);
                ImGui::Text("%lld", sig.strategy_id);

                if (!sig.kv_cache.empty() && ImGui::IsItemHovered()) {
                    ImGui::BeginTooltip();
                    for (const auto& [key, value] : sig.kv_cache) {
                        ImGui::Text("  %s: %.6f", key.c_str(), value);
                    }
                    ImGui::EndTooltip();
                }
            }
            ImGui::EndTable();
        }
    }

    // ── Payload ─────────────────────────────────────────────────────────
    if (!tel.payload.is_null() && tel.payload.is_object() &&
        ImGui::CollapsingHeader("Payload",
                                ImGuiTreeNodeFlags_DefaultOpen)) {
        if (ImGui::BeginTable("TelPayload", 2,
                              ImGuiTableFlags_Borders |
                                  ImGuiTableFlags_RowBg |
                                  ImGuiTableFlags_Resizable)) {
            ImGui::TableSetupColumn("Key");
            ImGui::TableSetupColumn("Value");
            ImGui::TableHeadersRow();

            for (const auto& [key, value] : tel.payload.items()) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::Text("%s", key.c_str());
                ImGui::TableSetColumnIndex(1);
                if (value.is_number_float())
                    ImGui::Text("%.6f", value.get<double>());
                else if (value.is_number_integer())
                    ImGui::Text("%lld", value.get<long long>());
                else if (value.is_string())
                    ImGui::Text("%s", value.get<std::string>().c_str());
                else
                    ImGui::Text("%s", value.dump().c_str());
            }
            ImGui::EndTable();
        }
    }

    // ── Orders ──────────────────────────────────────────────────────────
    if (!tel.orders.empty()) {
        std::string orders_header =
            "Orders (" + std::to_string(tel.orders.size()) + " active)";
        if (ImGui::CollapsingHeader(orders_header.c_str(),
                                    ImGuiTreeNodeFlags_DefaultOpen)) {
            if (ImGui::BeginTable("TelOrders", 6,
                                  ImGuiTableFlags_Borders |
                                      ImGuiTableFlags_RowBg |
                                      ImGuiTableFlags_Resizable |
                                      ImGuiTableFlags_ScrollY)) {
                ImGui::TableSetupColumn("Side");
                ImGui::TableSetupColumn("Symbol");
                ImGui::TableSetupColumn("Price");
                ImGui::TableSetupColumn("Qty");
                ImGui::TableSetupColumn("Filled");
                ImGui::TableSetupColumn("Age");
                ImGui::TableHeadersRow();

                for (const auto& order : tel.orders) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    bool is_buy =
                        order.side == Core::OrderSide::BUY;
                    ImGui::PushStyleColor(
                        ImGuiCol_Text,
                        is_buy ? ImVec4(0.4f, 1.0f, 0.4f, 1.0f)
                               : ImVec4(1.0f, 0.4f, 0.4f, 1.0f));
                    ImGui::Text("%s", is_buy ? "BID" : "ASK");
                    ImGui::PopStyleColor();
                    ImGui::TableSetColumnIndex(1);
                    ImGui::Text("%s", order.symbol.c_str());
                    ImGui::TableSetColumnIndex(2);
                    ImGui::Text("%s",
                                order.price.toString().c_str());
                    ImGui::TableSetColumnIndex(3);
                    ImGui::Text("%s",
                                order.quantity.toString().c_str());
                    ImGui::TableSetColumnIndex(4);
                    ImGui::Text(
                        "%s",
                        order.filled_quantity.toString().c_str());
                    ImGui::TableSetColumnIndex(5);
                    if (order.create_timestamp > 0) {
                        long long age_ms =
                            now_ms - order.create_timestamp;
                        ImGui::Text("%.1fs", age_ms / 1000.0);
                    } else {
                        ImGui::Text("-");
                    }
                }
                ImGui::EndTable();
            }
        }
    }

    // ── Books ───────────────────────────────────────────────────────────
    if (!tel.books.empty() &&
        ImGui::CollapsingHeader("Books",
                                ImGuiTreeNodeFlags_DefaultOpen)) {
        for (const auto& book : tel.books) {
            std::string label = book.symbol + " " +
                                book.exchange_name + "/" +
                                book.market_type;
            if (ImGui::TreeNodeEx(label.c_str(),
                                  ImGuiTreeNodeFlags_DefaultOpen)) {
                std::string table_id = "TelBook_" + label;
                if (ImGui::BeginTable(table_id.c_str(), 2,
                                      ImGuiTableFlags_Borders |
                                          ImGuiTableFlags_RowBg)) {
                    ImGui::TableSetupColumn("Price");
                    ImGui::TableSetupColumn("Qty");
                    ImGui::TableHeadersRow();

                    // Asks (red, ascending)
                    for (const auto& [price, qty] : book.levels.asks) {
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::PushStyleColor(
                            ImGuiCol_Text,
                            ImVec4(1.0f, 0.4f, 0.4f, 1.0f));
                        ImGui::Text("%.8g", price);
                        ImGui::PopStyleColor();
                        ImGui::TableSetColumnIndex(1);
                        ImGui::Text("%.8g", qty);
                    }
                    // Bids (green, descending)
                    for (const auto& [price, qty] : book.levels.bids) {
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::PushStyleColor(
                            ImGuiCol_Text,
                            ImVec4(0.4f, 1.0f, 0.4f, 1.0f));
                        ImGui::Text("%.8g", price);
                        ImGui::PopStyleColor();
                        ImGui::TableSetColumnIndex(1);
                        ImGui::Text("%.8g", qty);
                    }
                    ImGui::EndTable();
                }
                ImGui::TreePop();
            }
        }
    }

    // ── Trades ──────────────────────────────────────────────────────────
    if (!tel.trades.empty()) {
        std::string trades_header =
            "Trades (" + std::to_string(tel.trades.size()) + " active)";
        if (ImGui::CollapsingHeader(trades_header.c_str(),
                                    ImGuiTreeNodeFlags_DefaultOpen)) {
            if (ImGui::BeginTable("TelTrades", 5,
                                  ImGuiTableFlags_Borders |
                                      ImGuiTableFlags_RowBg |
                                      ImGuiTableFlags_Resizable)) {
                ImGui::TableSetupColumn("Symbol");
                ImGui::TableSetupColumn("Side");
                ImGui::TableSetupColumn("Qty");
                ImGui::TableSetupColumn("Open Price");
                ImGui::TableSetupColumn("PnL");
                ImGui::TableHeadersRow();

                for (const auto& trade : tel.trades) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::Text("%s", trade.symbol.c_str());
                    ImGui::TableSetColumnIndex(1);
                    bool is_long =
                        trade.type == Core::TradeType::LONG;
                    ImGui::PushStyleColor(
                        ImGuiCol_Text,
                        is_long ? ImVec4(0.4f, 1.0f, 0.4f, 1.0f)
                                : ImVec4(1.0f, 0.4f, 0.4f, 1.0f));
                    ImGui::Text("%s", is_long ? "LONG" : "SHORT");
                    ImGui::PopStyleColor();
                    ImGui::TableSetColumnIndex(2);
                    ImGui::Text("%s",
                                trade.open_quantity.toString().c_str());
                    ImGui::TableSetColumnIndex(3);
                    ImGui::Text("%s",
                                trade.open_price.toString().c_str());
                    ImGui::TableSetColumnIndex(4);
                    double pnl = trade.pnl.toDouble();
                    ImGui::PushStyleColor(
                        ImGuiCol_Text,
                        pnl >= 0 ? ImVec4(0.4f, 1.0f, 0.4f, 1.0f)
                                 : ImVec4(1.0f, 0.4f, 0.4f, 1.0f));
                    ImGui::Text("%.4f", pnl);
                    ImGui::PopStyleColor();
                }
                ImGui::EndTable();
            }
        }
    }

    // ── Inventories ─────────────────────────────────────────────────────
    if (!tel.inventories.empty() &&
        ImGui::CollapsingHeader("Inventories")) {
        if (ImGui::BeginTable("TelInv", 4,
                              ImGuiTableFlags_Borders |
                                  ImGuiTableFlags_RowBg |
                                  ImGuiTableFlags_Resizable)) {
            ImGui::TableSetupColumn("Asset");
            ImGui::TableSetupColumn("Total");
            ImGui::TableSetupColumn("Used");
            ImGui::TableSetupColumn("Free");
            ImGui::TableHeadersRow();

            for (const auto& inv : tel.inventories) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::Text("%s", inv.asset.c_str());
                ImGui::TableSetColumnIndex(1);
                ImGui::Text("%s", inv.total.toString().c_str());
                ImGui::TableSetColumnIndex(2);
                ImGui::Text("%s", inv.used.toString().c_str());
                ImGui::TableSetColumnIndex(3);
                ImGui::Text("%s", inv.free.toString().c_str());
            }
            ImGui::EndTable();
        }
    }
}

}  // namespace Charting
