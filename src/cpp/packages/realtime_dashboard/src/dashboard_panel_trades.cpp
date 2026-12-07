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

void Dashboard::render_trades_panel() {

        begin_pane(PanelSlot::Trades);

    // Calculate total trades across all symbols (sim + live)
    std::vector<std::pair<std::string, const Core::Trade*>> all_trades;
    for (const auto& [symbol, symbol_trades] : trades) {
        for (const auto& trade : symbol_trades) {
            all_trades.emplace_back(symbol, &trade);
        }
    }
    for (const auto& [symbol, symbol_trades] : live_trades) {
        for (const auto& trade : symbol_trades) {
            all_trades.emplace_back(symbol, &trade);
        }
    }

    // Sort trades by open time (most recent first)
    std::sort(all_trades.begin(), all_trades.end(),
              [](const auto& a, const auto& b) {
                  return a.second->open_time_ms > b.second->open_time_ms;
              });

    if (all_trades.empty()) {
        ImGui::Text("No active trades");
        end_pane();
        return;
    }

    // Add filters
    static char symbol_filter[32] = "";
    ImGui::InputText("Filter by Symbol / Asset ID", symbol_filter, sizeof(symbol_filter));
    ImGui::SameLine();
    if (ImGui::Button("Clear##trades_filter")) {
        symbol_filter[0] = '\0';
    }
    if (strlen(symbol_filter) > 0) {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(1.0f, 1.0f, 0.0f, 1.0f), "(filtered)");
    }

    static int trade_type_filter = -1;  // -1 = all, 0 = long, 1 = short
    ImGui::SameLine();
    ImGui::Combo("Type", &trade_type_filter, "All\0Long\0Short\0");

    static int source_filter = 0;  // 0 = all, 1 = live, 2 = sim
    ImGui::SameLine();
    ImGui::Combo("Source", &source_filter, "All\0Live\0Sim\0");

    // Recent N minutes filter
    static int recent_minutes = 0;  // 0 = show all
    ImGui::SameLine();
    ImGui::SetNextItemWidth(120);
    ImGui::InputInt("Last N min", &recent_minutes);
    if (recent_minutes < 0) recent_minutes = 0;

    long long now_ms = last_market_event_time;
    long long cutoff_ms = 0;
    if (recent_minutes > 0 && now_ms > 0) {
        cutoff_ms = now_ms - static_cast<long long>(recent_minutes) * 60 * 1000;
    }

    // Apply filters and create filtered list
    std::vector<std::pair<std::string, const Core::Trade*>> filtered_trades;
    filtered_trades.reserve(all_trades.size());

    for (const auto& [symbol, trade] : all_trades) {
        // Apply symbol filter
        if (strlen(symbol_filter) > 0 &&
            symbol.find(symbol_filter) == std::string::npos &&
            trade->clob_token_id.find(symbol_filter) == std::string::npos) {
            continue;
        }

        // Apply type filter
        if (trade_type_filter == 0 && trade->type != Core::TradeType::LONG) {
            continue;
        }
        if (trade_type_filter == 1 && trade->type != Core::TradeType::SHORT) {
            continue;
        }

        // Apply source filter
        if (source_filter == 1 && !trade->is_live_trade) continue;
        if (source_filter == 2 && trade->is_live_trade) continue;

        // Apply recent minutes filter
        if (cutoff_ms > 0 && trade->open_time_ms < cutoff_ms) {
            continue;
        }

        filtered_trades.emplace_back(symbol, trade);
    }

    // Show trade count
    ImGui::Text("Showing %zu trades", filtered_trades.size());
    ImGui::Separator();

    // Use ImGui's virtual scrolling table
    if (ImGui::BeginTable("TradesTable", 16,
                          ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_Borders | ImGuiTableFlags_Resizable)) {
        ImGui::TableSetupColumn("Source");
        ImGui::TableSetupColumn("Outcome");
        ImGui::TableSetupColumn("CLOB ID");
        ImGui::TableSetupColumn("Symbol");
        ImGui::TableSetupColumn("Type");
        ImGui::TableSetupColumn("Open Time");
        ImGui::TableSetupColumn("Close Time");
        ImGui::TableSetupColumn("Open Price");
        ImGui::TableSetupColumn("Close Price");
        ImGui::TableSetupColumn("Enter Qty");
        ImGui::TableSetupColumn("Exit Qty");
        ImGui::TableSetupColumn("P&L");
        ImGui::TableSetupColumn("P&L %");
        ImGui::TableSetupColumn("EV (bp)");  // pnl / (entry+exit notional) × 10000, matches summary
        ImGui::TableSetupColumn("Fees");
        ImGui::TableSetupColumn("Duration");
        ImGui::TableHeadersRow();

        // Set up virtual scrolling
        ImGuiListClipper clipper;
        clipper.Begin(filtered_trades.size());

        while (clipper.Step()) {
            for (int row = clipper.DisplayStart; row < clipper.DisplayEnd;
                 row++) {
                const auto& [symbol, trade] = filtered_trades[row];

                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);

                // Invisible selectable spanning the full row for click detection
                char row_id[32];
                snprintf(row_id, sizeof(row_id), "##trade_row_%d", row);
                if (ImGui::Selectable(row_id, false, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap, ImVec2(0, 0))) {
                    strncpy(symbol_filter, symbol.c_str(), sizeof(symbol_filter) - 1);
                    symbol_filter[sizeof(symbol_filter) - 1] = '\0';
                }
                ImGui::SameLine();

                // Apply blue tint background for live trades
                if (trade->is_live_trade) {
                    ImGui::TableSetBgColor(
                        ImGuiTableBgTarget_RowBg1,
                        ImGui::GetColorU32(
                            ImVec4(0.1f, 0.15f, 0.3f, 0.4f)));
                }

                // Source
                ImGui::TableSetColumnIndex(0);
                if (trade->is_live_trade) {
                    ImGui::TextColored(ImVec4(0.3f, 0.5f, 1.0f, 1.0f),
                                       "LIVE");
                } else {
                    ImGui::Text("SIM");
                }

                // Outcome with direction indicator
                ImGui::TableSetColumnIndex(1);
                {
                    auto it =
                        clob_to_outcome_persistent.find(trade->clob_token_id);
                    std::string outcome_label =
                        (it != clob_to_outcome_persistent.end()) ? it->second
                                                                 : "-";
                    const char* direction =
                        (trade->type == Core::TradeType::LONG) ? "^" : "v";
                    ImVec4 dir_color = (trade->type == Core::TradeType::LONG)
                                           ? ImVec4(0.2f, 0.9f, 0.2f, 1.0f)
                                           : ImVec4(0.9f, 0.2f, 0.2f, 1.0f);
                    ImGui::TextColored(dir_color, "%s", direction);
                    ImGui::SameLine();
                    ImGui::TextColored(ImVec4(0.4f, 0.8f, 1.0f, 1.0f), "%s",
                                       outcome_label.c_str());
                }

                // CLOB ID
                ImGui::TableSetColumnIndex(2);
                {
                    const auto& cid = trade->clob_token_id;
                    if (cid.size() > 12) {
                        ImGui::Text("%s...", cid.substr(0, 12).c_str());
                    } else {
                        ImGui::Text("%s", cid.c_str());
                    }
                }

                // Symbol
                ImGui::TableSetColumnIndex(3);
                ImGui::Text("%s", symbol.c_str());

                // Type
                ImGui::TableSetColumnIndex(4);
                ImGui::TextColored(
                    trade->type == Core::TradeType::LONG
                        ? ImVec4(0.0f, 0.8f, 0.0f, 1.0f)
                        : ImVec4(0.8f, 0.0f, 0.0f, 1.0f),
                    "%s",
                    trade->type == Core::TradeType::LONG ? "LONG" : "SHORT");

                // Open Time
                ImGui::TableSetColumnIndex(5);
                time_t open_time_sec = trade->open_time_ms / 1000;
                char open_time_buffer[32];
                struct tm* open_timeinfo = gmtime(&open_time_sec);
                strftime(open_time_buffer, sizeof(open_time_buffer),
                         "%y-%m-%d %H:%M:%S", open_timeinfo);
                ImGui::Text("%s", open_time_buffer);

                // Close Time
                ImGui::TableSetColumnIndex(6);
                if (trade->close_time_ms > 0) {
                    time_t close_time_sec = trade->close_time_ms / 1000;
                    char close_time_buffer[32];
                    struct tm* close_timeinfo = gmtime(&close_time_sec);
                    strftime(close_time_buffer, sizeof(close_time_buffer),
                             "%y-%m-%d %H:%M:%S", close_timeinfo);
                    ImGui::Text("%s", close_time_buffer);
                } else {
                    ImGui::Text("Active");
                }

                // Open/Close Price - use fills-based avg for sim trades,
                // fall back to direct fields for live trades (no fills)
                ImGui::TableSetColumnIndex(7);
                double display_open_price, display_close_price;
                {
                    if (trade->is_live_trade) {
                        display_open_price = trade->open_price.toDouble();
                        display_close_price = trade->close_price.toDouble();
                    } else {
                        auto [avg_open, avg_close] =
                            trade->get_open_and_close_price();
                        display_open_price = avg_open.toDouble();
                        display_close_price = avg_close.toDouble();
                    }
                    ImGui::Text("$%.4f", display_open_price);

                    ImGui::TableSetColumnIndex(8);
                    ImGui::Text("$%.4f", display_close_price);
                }

                // Enter Qty
                ImGui::TableSetColumnIndex(9);
                {
                    if (trade->is_live_trade) {
                        ImGui::Text("%.4f",
                                    trade->open_quantity.toDouble());
                    } else {
                        double enter_qty = 0.0;
                        for (const auto& f : trade->open_fills) {
                            enter_qty += f.fill_amount.toDouble();
                        }
                        ImGui::Text("%.4f", enter_qty);
                    }
                }

                // Exit Qty
                ImGui::TableSetColumnIndex(10);
                {
                    if (trade->is_live_trade) {
                        ImGui::Text("%.4f",
                                    trade->closed_quantity.toDouble());
                    } else {
                        double exit_qty = 0.0;
                        for (const auto& f : trade->close_fills) {
                            exit_qty += f.fill_amount.toDouble();
                        }
                        ImGui::Text("%.4f", exit_qty);
                    }
                }

                // P&L
                ImGui::TableSetColumnIndex(11);
                double dynamic_pnl;
                {
                    if (trade->is_live_trade) {
                        dynamic_pnl = trade->pnl.toDouble();
                    } else {
                        double closed_qty =
                            trade->closed_quantity.toDouble();
                        if (trade->type == Core::TradeType::LONG) {
                            dynamic_pnl =
                                closed_qty *
                                (display_close_price - display_open_price);
                        } else {
                            dynamic_pnl =
                                closed_qty *
                                (display_open_price - display_close_price);
                        }
                    }
                    ImGui::TextColored(dynamic_pnl >= 0
                                           ? ImVec4(0.0f, 0.8f, 0.0f, 1.0f)
                                           : ImVec4(0.8f, 0.0f, 0.0f, 1.0f),
                                       "$%.2f", dynamic_pnl);

                    // P&L %
                    ImGui::TableSetColumnIndex(12);
                    double dynamic_pnl_pct;
                    if (trade->is_live_trade) {
                        dynamic_pnl_pct =
                            trade->pnl_percentage.toDouble();
                    } else {
                        double open_notional =
                            trade->open_quantity.toDouble() *
                            display_open_price;
                        dynamic_pnl_pct =
                            open_notional != 0.0
                                ? (dynamic_pnl / open_notional) * 100.0
                                : 0.0;
                    }
                    ImGui::TextColored(dynamic_pnl_pct >= 0
                                           ? ImVec4(0.0f, 0.8f, 0.0f, 1.0f)
                                           : ImVec4(0.8f, 0.0f, 0.0f, 1.0f),
                                       "%.2f%%", dynamic_pnl_pct);
                }

                // EV (bp) — matches summary's ev_pct_of_volume = pnl / (entry + exit notional).
                // For symmetric in/out fills volume ≈ 2 × open_notional, so EV_bp ≈ pnl_pct × 50.
                ImGui::TableSetColumnIndex(13);
                {
                    double ev_bp = (display_open_price != 0.0)
                                       ? (dynamic_pnl /
                                          (trade->open_quantity.toDouble() *
                                           display_open_price * 2.0)) *
                                             10000.0
                                       : 0.0;
                    ImGui::TextColored(ev_bp >= 0 ? ImVec4(0.0f, 0.8f, 0.0f, 1.0f)
                                                  : ImVec4(0.8f, 0.0f, 0.0f, 1.0f),
                                       "%+.2f", ev_bp);
                }

                // Fees
                ImGui::TableSetColumnIndex(14);
                ImGui::Text("$%.2f", trade->fees.toDouble());

                // Duration
                ImGui::TableSetColumnIndex(15);
                if (trade->close_time_ms > 0) {
                    long long duration_ms =
                        trade->close_time_ms - trade->open_time_ms;
                    long long duration_sec = duration_ms / 1000;
                    long long duration_min = duration_sec / 60;
                    long long duration_hours = duration_min / 60;
                    long long duration_days = duration_hours / 24;

                    if (duration_days > 0) {
                        ImGui::Text("%lldd %lldh", duration_days,
                                    duration_hours % 24);
                    } else if (duration_hours > 0) {
                        ImGui::Text("%lldh %lldm", duration_hours,
                                    duration_min % 60);
                    } else if (duration_min > 0) {
                        ImGui::Text("%lldm %llds", duration_min,
                                    duration_sec % 60);
                    } else {
                        ImGui::Text("%llds", duration_sec);
                    }
                } else {
                    ImGui::Text("Active");
                }
            }
        }

        ImGui::EndTable();
    }

    end_pane();
}

}  // namespace Charting
