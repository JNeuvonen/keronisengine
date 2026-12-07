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

void Dashboard::render_orders_panel() {

        begin_pane(PanelSlot::Orders);

    // Add symbol filter input
    static char symbol_filter[256] = "";
    ImGui::InputText("Filter by Symbol", symbol_filter, sizeof(symbol_filter));
    ImGui::SameLine();
    if (ImGui::Button("Clear")) {
        symbol_filter[0] = '\0';
    }
    ImGui::Separator();

    // Calculate total orders across all symbols
    bool has_symbol_filter = strlen(symbol_filter) > 0;
    std::vector<std::pair<std::string, const Core::Order*>> all_orders;
    for (const auto& [symbol, symbol_orders] : orders) {
        // Apply symbol filter
        if (has_symbol_filter) {
            std::string filter_str(symbol_filter);
            if (symbol.find(filter_str) == std::string::npos) {
                continue;
            }
        }

        for (const auto& order : symbol_orders) {
            all_orders.emplace_back(symbol, &order);
        }
    }

    // When showing all orders (no filter), group by outcome_name then sort by
    // create time within each group. Otherwise just sort by create time.
    if (!has_symbol_filter) {
        std::sort(
            all_orders.begin(), all_orders.end(),
            [](const auto& a, const auto& b) {
                if (a.second->outcome_name != b.second->outcome_name) {
                    return a.second->outcome_name < b.second->outcome_name;
                }
                return a.second->create_timestamp > b.second->create_timestamp;
            });
    } else {
        std::sort(all_orders.begin(), all_orders.end(),
                  [](const auto& a, const auto& b) {
                      return a.second->create_timestamp >
                             b.second->create_timestamp;
                  });
    }

    if (all_orders.empty()) {
        ImGui::Text("No orders placed yet");
        end_pane();
        return;
    }

    // Show order count
    ImGui::Text("Showing %zu orders", all_orders.size());
    ImGui::Separator();

    // Use ImGui's virtual scrolling table
    int num_columns = has_symbol_filter ? 9 : 10;
    if (ImGui::BeginTable("OrdersTable", num_columns,
                          ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_Borders)) {
        if (!has_symbol_filter) {
            ImGui::TableSetupColumn("Outcome");
        }
        ImGui::TableSetupColumn("Create Time");
        ImGui::TableSetupColumn("Symbol");
        ImGui::TableSetupColumn("Side");
        ImGui::TableSetupColumn("Type");
        ImGui::TableSetupColumn("Status");
        ImGui::TableSetupColumn("Price");
        ImGui::TableSetupColumn("Quantity");
        ImGui::TableSetupColumn("Filled");
        ImGui::TableSetupColumn("Cancel Age");
        ImGui::TableHeadersRow();

        std::string prev_outcome;
        bool first_row = true;

        // Set up virtual scrolling
        ImGuiListClipper clipper;
        clipper.Begin(all_orders.size());

        while (clipper.Step()) {
            for (int row = clipper.DisplayStart; row < clipper.DisplayEnd;
                 row++) {
                const auto& [symbol, order] = all_orders[row];

                ImGui::TableNextRow();
                int col = 0;

                // Outcome column (only when showing all)
                if (!has_symbol_filter) {
                    ImGui::TableSetColumnIndex(col++);
                    const std::string& outcome = order->outcome_name;
                    // Show outcome name, highlight group boundaries
                    if (first_row || outcome != prev_outcome) {
                        ImGui::TextColored(
                            ImVec4(0.4f, 0.8f, 1.0f, 1.0f), "%s",
                            outcome.empty() ? "-" : outcome.c_str());
                        prev_outcome = outcome;
                        first_row = false;
                    } else {
                        ImGui::TextColored(
                            ImVec4(0.4f, 0.6f, 0.7f, 0.6f), "%s",
                            outcome.empty() ? "-" : outcome.c_str());
                    }
                }

                // Create Time
                ImGui::TableSetColumnIndex(col++);
                time_t create_time_sec = order->create_timestamp / 1000;
                char create_time_buffer[32];
                struct tm* create_timeinfo = gmtime(&create_time_sec);
                strftime(create_time_buffer, sizeof(create_time_buffer),
                         "%Y-%m-%d %H:%M:%S", create_timeinfo);
                ImGui::Text("%s", create_time_buffer);

                // Symbol
                ImGui::TableSetColumnIndex(col++);
                ImGui::Text("%s", symbol.c_str());

                // Side (with color coding)
                ImGui::TableSetColumnIndex(col++);
                if (order->side == Core::OrderSide::BUY) {
                    ImGui::PushStyleColor(
                        ImGuiCol_Text,
                        ImVec4(0.0f, 1.0f, 0.0f, 1.0f));  // Green for BUY
                    ImGui::Text("BUY");
                    ImGui::PopStyleColor();
                } else {
                    ImGui::PushStyleColor(
                        ImGuiCol_Text,
                        ImVec4(1.0f, 0.0f, 0.0f, 1.0f));  // Red for SELL
                    ImGui::Text("SELL");
                    ImGui::PopStyleColor();
                }

                // Type
                ImGui::TableSetColumnIndex(col++);
                ImGui::Text("%s", order->type == Core::OrderType::LIMIT
                                      ? "LIMIT"
                                      : "MARKET");

                // Status
                ImGui::TableSetColumnIndex(col++);
                std::string status = order->status;

                // Update status based on filled/canceled tracking
                if (filled_order_ids.find(order->id) !=
                    filled_order_ids.end()) {
                    status = "FILLED";
                    ImGui::PushStyleColor(
                        ImGuiCol_Text,
                        ImVec4(0.0f, 1.0f, 0.0f, 1.0f));  // Green
                } else if (canceled_order_ids.find(order->id) !=
                           canceled_order_ids.end()) {
                    status = "CANCELED";
                    ImGui::PushStyleColor(
                        ImGuiCol_Text, ImVec4(0.7f, 0.7f, 0.7f, 1.0f));  // Grey
                } else if (status == "WORKING") {
                    ImGui::PushStyleColor(
                        ImGuiCol_Text,
                        ImVec4(1.0f, 1.0f, 0.0f, 1.0f));  // Yellow
                } else {
                    ImGui::PushStyleColor(
                        ImGuiCol_Text,
                        ImVec4(1.0f, 1.0f, 1.0f, 1.0f));  // White
                }

                ImGui::Text("%s", status.c_str());
                ImGui::PopStyleColor();

                // Price
                ImGui::TableSetColumnIndex(col++);
                ImGui::Text("%.8f", order->price.toDouble());

                // Quantity
                ImGui::TableSetColumnIndex(col++);
                ImGui::Text("%.8f", order->quantity.toDouble());

                // Filled Quantity (updated from order fills)
                ImGui::TableSetColumnIndex(col++);
                double filled_qty = order->filled_quantity.toDouble();

                // If order is marked as filled, show full quantity
                if (filled_order_ids.find(order->id) !=
                    filled_order_ids.end()) {
                    filled_qty = order->quantity.toDouble();
                }

                ImGui::Text("%.8f", filled_qty);

                // Cancel Age
                ImGui::TableSetColumnIndex(col++);
                if (order->cancel_timestamp > 0) {
                    long long now_ms = DatetimeUtils::get_current_time_ms();
                    long long age_ms = now_ms - order->cancel_timestamp;
                    long long age_s = age_ms / 1000;
                    if (age_s < 60) {
                        ImGui::TextColored(
                            ImVec4(1.0f, 0.5f, 0.0f, 1.0f), "%llds",
                            age_s);
                    } else {
                        ImGui::TextColored(
                            ImVec4(1.0f, 0.0f, 0.0f, 1.0f), "%lldm%llds",
                            age_s / 60, age_s % 60);
                    }
                } else {
                    ImGui::TextDisabled("-");
                }
            }
        }

        ImGui::EndTable();
    }

    end_pane();
}

void Dashboard::render_active_orderbook_panel() {

        begin_pane(PanelSlot::ActiveOrderbook);

    if (backtest_realtime_view && !is_polling_mode) {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(0.0f, 1.0f, 0.5f, 1.0f), "[LIVE]");
    }

    if (orderbook_symbols.empty() || current_active_orders.empty()) {
        ImGui::Text("No active orders");
        end_pane();
        return;
    }

    // Symbol selector
    const char* preview =
        orderbook_symbols[orderbook_selected_symbol_idx].c_str();
    if (ImGui::BeginCombo("Symbol", preview)) {
        for (int i = 0; i < static_cast<int>(orderbook_symbols.size()); i++) {
            bool is_selected = (orderbook_selected_symbol_idx == i);
            if (ImGui::Selectable(orderbook_symbols[i].c_str(), is_selected)) {
                orderbook_selected_symbol_idx = i;
            }
            if (is_selected) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }

    const std::string& selected_symbol =
        orderbook_symbols[orderbook_selected_symbol_idx];

    // Reset clob_id selection when symbol changes
    if (orderbook_prev_symbol_idx != orderbook_selected_symbol_idx) {
        orderbook_selected_clob_idx = 0;
        orderbook_prev_symbol_idx = orderbook_selected_symbol_idx;
    }

    // Build clob_id list for selected symbol
    orderbook_clob_ids.clear();
    std::set<std::string> clob_set;
    for (const auto& order : current_active_orders) {
        if (order.symbol == selected_symbol && !order.clob_id.empty()) {
            clob_set.insert(order.clob_id);
        }
    }
    orderbook_clob_ids.assign(clob_set.begin(), clob_set.end());

    // Show CLOB ID dropdown only when polymarket orders exist
    if (!orderbook_clob_ids.empty()) {
        if (orderbook_selected_clob_idx >
            static_cast<int>(orderbook_clob_ids.size())) {
            orderbook_selected_clob_idx = 0;
        }

        const char* clob_preview =
            orderbook_selected_clob_idx == 0
                ? "All"
                : orderbook_clob_ids[orderbook_selected_clob_idx - 1].c_str();

        if (ImGui::BeginCombo("CLOB ID", clob_preview)) {
            if (ImGui::Selectable("All", orderbook_selected_clob_idx == 0)) {
                orderbook_selected_clob_idx = 0;
            }
            for (int i = 0; i < static_cast<int>(orderbook_clob_ids.size());
                 i++) {
                bool is_selected = (orderbook_selected_clob_idx == i + 1);
                std::string label = orderbook_clob_ids[i];
                for (const auto& order : current_active_orders) {
                    if (order.clob_id == orderbook_clob_ids[i] &&
                        !order.outcome_name.empty()) {
                        label = order.outcome_name + " (" +
                                orderbook_clob_ids[i].substr(0, 8) + "...)";
                        break;
                    }
                }
                if (ImGui::Selectable(label.c_str(), is_selected)) {
                    orderbook_selected_clob_idx = i + 1;
                }
            }
            ImGui::EndCombo();
        }
    }

    // Determine selected clob_id filter
    std::string selected_clob = "";
    if (orderbook_selected_clob_idx > 0 &&
        orderbook_selected_clob_idx <=
            static_cast<int>(orderbook_clob_ids.size())) {
        selected_clob = orderbook_clob_ids[orderbook_selected_clob_idx - 1];
    }

    // When "All" is selected, group by outcome_name
    bool show_all_grouped =
        selected_clob.empty() && !orderbook_clob_ids.empty();

    if (show_all_grouped) {
        // Build outcome -> orders map
        std::map<std::string, std::vector<const Core::Order*>> outcome_groups;
        for (const auto& order : current_active_orders) {
            if (order.symbol != selected_symbol) continue;
            std::string outcome = order.outcome_name.empty()
                                      ? "(no outcome)"
                                      : order.outcome_name;
            outcome_groups[outcome].push_back(&order);
        }

        for (const auto& [outcome, group_orders] : outcome_groups) {
            // Split into bids and asks
            std::vector<const Core::Order*> bids;
            std::vector<const Core::Order*> asks;
            for (const auto* order : group_orders) {
                if (order->side == Core::OrderSide::BUY) {
                    bids.push_back(order);
                } else {
                    asks.push_back(order);
                }
            }

            std::sort(bids.begin(), bids.end(),
                      [](const Core::Order* a, const Core::Order* b) {
                          return a->price > b->price;
                      });
            std::sort(asks.begin(), asks.end(),
                      [](const Core::Order* a, const Core::Order* b) {
                          return a->price < b->price;
                      });

            // Outcome header
            ImGui::TextColored(ImVec4(0.4f, 0.8f, 1.0f, 1.0f), "%s",
                               outcome.c_str());
            ImGui::SameLine();
            ImGui::TextDisabled("(A:%zu B:%zu)", asks.size(), bids.size());

            // Unique table IDs per outcome group
            std::string asks_id = "Asks##" + outcome;
            std::string bids_id = "Bids##" + outcome;

            // Asks
            ImGui::PushStyleColor(ImGuiCol_Text,
                                  ImVec4(1.0f, 0.4f, 0.4f, 1.0f));
            if (ImGui::BeginTable(
                    asks_id.c_str(), 7,
                    ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg)) {
                ImGui::TableSetupColumn("Price");
                ImGui::TableSetupColumn("Qty");
                ImGui::TableSetupColumn("Cumulative");
                ImGui::TableSetupColumn("Filled");
                ImGui::TableSetupColumn("Created");
                ImGui::TableSetupColumn("Age");
                ImGui::TableSetupColumn("Order ID");
                ImGui::TableHeadersRow();

                double cumulative = 0.0;
                std::vector<double> ask_cumulatives(asks.size());
                for (int i = static_cast<int>(asks.size()) - 1; i >= 0; i--) {
                    cumulative += asks[i]->quantity.toDouble();
                    ask_cumulatives[i] = cumulative;
                }
                for (int i = static_cast<int>(asks.size()) - 1; i >= 0; i--) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::Text("%.6f", asks[i]->price.toDouble());
                    ImGui::TableNextColumn();
                    ImGui::Text("%.4f", asks[i]->quantity.toDouble());
                    ImGui::TableNextColumn();
                    ImGui::Text("%.4f", ask_cumulatives[i]);
                    ImGui::TableNextColumn();
                    ImGui::Text("%.4f", asks[i]->filled_quantity.toDouble());
                    ImGui::TableNextColumn();
                    ImGui::Text("%s", Format::order_created_time(
                                          asks[i]->create_timestamp)
                                          .c_str());
                    ImGui::TableNextColumn();
                    ImGui::Text("%s",
                                Format::order_age(asks[i]->create_timestamp,
                                                 last_market_event_time)
                                    .c_str());
                    ImGui::TableNextColumn();
                    ImGui::Text("%llu", asks[i]->id);
                }
                ImGui::EndTable();
            }
            ImGui::PopStyleColor();

            // Bids
            ImGui::PushStyleColor(ImGuiCol_Text,
                                  ImVec4(0.4f, 1.0f, 0.4f, 1.0f));
            if (ImGui::BeginTable(
                    bids_id.c_str(), 7,
                    ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg)) {
                ImGui::TableSetupColumn("Price");
                ImGui::TableSetupColumn("Qty");
                ImGui::TableSetupColumn("Cumulative");
                ImGui::TableSetupColumn("Filled");
                ImGui::TableSetupColumn("Created");
                ImGui::TableSetupColumn("Age");
                ImGui::TableSetupColumn("Order ID");
                ImGui::TableHeadersRow();

                double cumulative = 0.0;
                for (const auto* bid : bids) {
                    cumulative += bid->quantity.toDouble();
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::Text("%.6f", bid->price.toDouble());
                    ImGui::TableNextColumn();
                    ImGui::Text("%.4f", bid->quantity.toDouble());
                    ImGui::TableNextColumn();
                    ImGui::Text("%.4f", cumulative);
                    ImGui::TableNextColumn();
                    ImGui::Text("%.4f", bid->filled_quantity.toDouble());
                    ImGui::TableNextColumn();
                    ImGui::Text("%s",
                                Format::order_created_time(bid->create_timestamp)
                                    .c_str());
                    ImGui::TableNextColumn();
                    ImGui::Text("%s", Format::order_age(bid->create_timestamp,
                                                       last_market_event_time)
                                          .c_str());
                    ImGui::TableNextColumn();
                    ImGui::Text("%llu", bid->id);
                }
                ImGui::EndTable();
            }
            ImGui::PopStyleColor();

            ImGui::Separator();
        }
    } else {
        // Single clob_id or no clob_ids — original flat view
        std::vector<const Core::Order*> bids;
        std::vector<const Core::Order*> asks;

        for (const auto& order : current_active_orders) {
            if (order.symbol != selected_symbol) continue;
            if (!selected_clob.empty() && order.clob_id != selected_clob)
                continue;
            if (order.side == Core::OrderSide::BUY) {
                bids.push_back(&order);
            } else {
                asks.push_back(&order);
            }
        }

        std::sort(bids.begin(), bids.end(),
                  [](const Core::Order* a, const Core::Order* b) {
                      return a->price > b->price;
                  });
        std::sort(asks.begin(), asks.end(),
                  [](const Core::Order* a, const Core::Order* b) {
                      return a->price < b->price;
                  });

        ImGui::Text("Asks: %zu  |  Bids: %zu", asks.size(), bids.size());
        ImGui::Separator();

        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.4f, 0.4f, 1.0f));
        if (ImGui::BeginTable(
                "Asks", 7, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg)) {
            ImGui::TableSetupColumn("Price");
            ImGui::TableSetupColumn("Qty");
            ImGui::TableSetupColumn("Cumulative");
            ImGui::TableSetupColumn("Filled");
            ImGui::TableSetupColumn("Created");
            ImGui::TableSetupColumn("Age");
            ImGui::TableSetupColumn("Order ID");
            ImGui::TableHeadersRow();

            double cumulative = 0.0;
            std::vector<double> ask_cumulatives(asks.size());
            for (int i = static_cast<int>(asks.size()) - 1; i >= 0; i--) {
                cumulative += asks[i]->quantity.toDouble();
                ask_cumulatives[i] = cumulative;
            }
            for (int i = static_cast<int>(asks.size()) - 1; i >= 0; i--) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%.6f", asks[i]->price.toDouble());
                ImGui::TableNextColumn();
                ImGui::Text("%.4f", asks[i]->quantity.toDouble());
                ImGui::TableNextColumn();
                ImGui::Text("%.4f", ask_cumulatives[i]);
                ImGui::TableNextColumn();
                ImGui::Text("%.4f", asks[i]->filled_quantity.toDouble());
                ImGui::TableNextColumn();
                ImGui::Text("%s",
                            Format::order_created_time(asks[i]->create_timestamp)
                                .c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%s", Format::order_age(asks[i]->create_timestamp,
                                                   last_market_event_time)
                                      .c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%llu", asks[i]->id);
            }
            ImGui::EndTable();
        }
        ImGui::PopStyleColor();

        ImGui::Separator();

        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.4f, 1.0f, 0.4f, 1.0f));
        if (ImGui::BeginTable(
                "Bids", 7, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg)) {
            ImGui::TableSetupColumn("Price");
            ImGui::TableSetupColumn("Qty");
            ImGui::TableSetupColumn("Cumulative");
            ImGui::TableSetupColumn("Filled");
            ImGui::TableSetupColumn("Created");
            ImGui::TableSetupColumn("Age");
            ImGui::TableSetupColumn("Order ID");
            ImGui::TableHeadersRow();

            double cumulative = 0.0;
            for (const auto* bid : bids) {
                cumulative += bid->quantity.toDouble();
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%.6f", bid->price.toDouble());
                ImGui::TableNextColumn();
                ImGui::Text("%.4f", bid->quantity.toDouble());
                ImGui::TableNextColumn();
                ImGui::Text("%.4f", cumulative);
                ImGui::TableNextColumn();
                ImGui::Text("%.4f", bid->filled_quantity.toDouble());
                ImGui::TableNextColumn();
                ImGui::Text(
                    "%s",
                    Format::order_created_time(bid->create_timestamp).c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%s", Format::order_age(bid->create_timestamp,
                                                   last_market_event_time)
                                      .c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%llu", bid->id);
            }
            ImGui::EndTable();
        }
        ImGui::PopStyleColor();
    }

    end_pane();
}

}  // namespace Charting
