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

void Dashboard::render_statistics() {

    if (timestamps.empty()) return;

        begin_pane(PanelSlot::Statistics);

    // Add timestamp display at the top
    time_t time_sec = last_market_event_time / 1000;  // Convert ms to seconds
    char date_buffer[32];
    struct tm* timeinfo = gmtime(&time_sec);
    strftime(date_buffer, sizeof(date_buffer), "%Y-%m-%d %H:%M:%S", timeinfo);

    // Calculate expected 1 year simulation time if we have enough data
    if (snapshots.size() >= 2) {
        const long long simulation_duration_ms =
            snapshots.back().timestamp_ms - snapshots.front().timestamp_ms;
        const double simulation_duration_seconds =
            simulation_duration_ms / 1000.0;

        const auto real_time_elapsed =
            last_snapshot.first - first_snapshot.first;
        const double real_time_seconds =
            std::chrono::duration<double>(real_time_elapsed).count();

        const double speedup_factor =
            simulation_duration_seconds / real_time_seconds;
        const double one_year_seconds = 365.0 * 24.0 * 3600.0;
        const double expected_time_for_one_year_hours =
            (one_year_seconds / speedup_factor) / 3600.0;

        ImGui::Text(
            "Last Market Event: %s | Expected 1 Year of simulation: %.1f hours",
            date_buffer, expected_time_for_one_year_hours);
    } else {
        ImGui::Text("Last Market Event: %s", date_buffer);
    }
    ImGui::Separator();

    // Calculate max drawdown
    double running_max = nav_values[0];
    double max_drawdown = 0.0;
    for (size_t i = 0; i < nav_values.size(); ++i) {
        running_max = std::max(running_max, nav_values[i]);
        double drawdown = ((nav_values[i] / running_max) - 1.0) * 100;
        max_drawdown = std::min(max_drawdown, drawdown);
    }

    // Calculate returns and CAGR
    double years =
        (snapshots.back().timestamp_ms - snapshots.front().timestamp_ms) /
        (365.0 * 24 * 60 * 60 * 1000);
    double nav_return = ((nav_values.back() / nav_values.front()) - 1.0) * 100;
    double bh_return = 0.0;
    double strategy_cagr =
        (std::pow(nav_values.back() / nav_values.front(), 1.0 / years) - 1.0) *
        100;
    double bh_cagr = 0.0;
    if (show_buy_and_hold && !buy_and_hold_returns.empty()) {
        bh_return =
            ((buy_and_hold_returns.back() / buy_and_hold_returns.front()) -
             1.0) *
            100;
        bh_cagr = (std::pow(buy_and_hold_returns.back() /
                                buy_and_hold_returns.front(),
                            1.0 / years) -
                   1.0) *
                  100;
    }

    // NAV stats
    ImGui::Columns(2, "nav_stats");
    ImGui::Text("Max NAV: $%.2f", max_nav);
    ImGui::NextColumn();
    ImGui::Text("Min NAV: $%.2f", min_nav);
    ImGui::Columns(1);

    ImGui::Text("Max Drawdown: %.1f%%", max_drawdown);

    // Exposure stats
    ImGui::Columns(2, "exposure_stats");
    ImGui::Text("Max Long: $%.2f", *std::max_element(long_exposures.begin(),
                                                     long_exposures.end()));
    ImGui::Text("Max Long/NAV: %.1f%%", max_long_ratio * 100);
    ImGui::NextColumn();
    ImGui::Text("Max Short: $%.2f", *std::max_element(short_exposures.begin(),
                                                      short_exposures.end()));
    ImGui::Text("Max Short/NAV: %.1f%%", max_short_ratio * 100);
    ImGui::Columns(1);

    // Return stats
    if (show_buy_and_hold) {
        ImGui::Columns(2, "return_stats");
        ImGui::Text("Strategy: %.1f%% (CAGR: %.1f%%)", nav_return,
                    strategy_cagr);
        ImGui::NextColumn();
        ImGui::Text("B&H: %.1f%% (CAGR: %.1f%%)", bh_return, bh_cagr);
        ImGui::Columns(1);
    } else {
        ImGui::Text("Strategy: %.1f%% (CAGR: %.1f%%)", nav_return,
                    strategy_cagr);
    }

    // Current values
    const auto& latest = snapshots.back();
    ImGui::Columns(2, "current_stats");
    ImGui::Text("NAV: $%.2f", latest.nav.toDouble());
    ImGui::Text("Long: $%.2f", latest.long_exposure.toDouble());
    ImGui::NextColumn();
    ImGui::Text("Margin: $%.2f", latest.margin_notional.toDouble());
    ImGui::Text("Short: $%.2f", latest.short_exposure.toDouble());
    ImGui::Columns(1);

    ImGui::Separator();
    ImGui::Text("Trade Statistics");

    // Calculate trade statistics
    int total_trades = 0;
    int winning_trades = 0;
    int losing_trades = 0;
    double total_trade_pnl = 0.0;
    double total_trade_pnl_pct = 0.0;
    int trades_with_pct = 0;
    double best_trade_pnl = 0.0;
    double worst_trade_pnl = 0.0;
    double total_fees = 0.0;
    double total_quote_asset_vol = 0;

    for (const auto& [symbol, symbol_trades] : trades) {
        total_trades += symbol_trades.size();
        for (const auto& trade : symbol_trades) {
            double trade_pnl = trade.pnl.toDouble();
            total_trade_pnl += trade_pnl;
            total_fees += trade.fees.toDouble();
            const double open_price = trade.open_price.toDouble();
            const double open_qty = trade.open_quantity.toDouble();
            total_quote_asset_vol +=
                trade.close_price.toDouble() *
                    trade.closed_quantity.toDouble() +
                open_price * open_qty;

            // Per-trade pnl as % of entry notional. trade.pnl is already
            // signed correctly for LONG/SHORT by the engine, so no side
            // adjustment needed here.
            const double entry_notional = open_price * open_qty;
            if (entry_notional > 0) {
                total_trade_pnl_pct += (trade_pnl / entry_notional) * 100.0;
                trades_with_pct++;
            }

            if (trade_pnl > 0) {
                winning_trades++;
                best_trade_pnl = std::max(best_trade_pnl, trade_pnl);
            } else if (trade_pnl < 0) {
                losing_trades++;
                worst_trade_pnl = std::min(worst_trade_pnl, trade_pnl);
            }
        }
    }

    double total_quote_asset_vol_mills = total_quote_asset_vol / 1000000;

    double win_rate =
        total_trades > 0 ? (winning_trades * 100.0) / total_trades : 0.0;
    double avg_trade_pnl =
        total_trades > 0 ? total_trade_pnl / total_trades : 0.0;
    double avg_trade_pnl_pct =
        trades_with_pct > 0 ? total_trade_pnl_pct / trades_with_pct : 0.0;

    // Trade stats
    ImGui::Columns(2, "trade_stats");
    ImGui::Text("Total Trades: %d", total_trades);
    ImGui::Text("Win Rate: %.1f%% (%d/%d)", win_rate, winning_trades,
                total_trades);
    ImGui::NextColumn();
    ImGui::Text("Avg Trade P&L: $%.2f", avg_trade_pnl);
    ImGui::TextColored(avg_trade_pnl_pct >= 0
                           ? ImVec4(0.0f, 0.8f, 0.0f, 1.0f)
                           : ImVec4(0.8f, 0.0f, 0.0f, 1.0f),
                       "Avg Trade P&L %%: %+.3f%%", avg_trade_pnl_pct);
    ImGui::Text("Total Fees: $%.2f", total_fees);
    ImGui::Text("Total Quote Asset Vol (m): $%.2f",
                total_quote_asset_vol_mills);
    ImGui::Columns(1);

    ImGui::Columns(2, "trade_pnl_stats");
    ImGui::TextColored(ImVec4(0.0f, 0.8f, 0.0f, 1.0f), "Best Trade: +$%.2f",
                       best_trade_pnl);
    ImGui::NextColumn();
    ImGui::TextColored(ImVec4(0.8f, 0.0f, 0.0f, 1.0f), "Worst Trade: $%.2f",
                       worst_trade_pnl);
    ImGui::Columns(1);

    ImGui::Separator();
    ImGui::Text("Period Statistics");

    // Daily Statistics
    ImGui::Columns(2, "daily_stats");
    if (!day_percentage_changes.empty()) {
        double last_daily = day_percentage_changes.back();
        ImGui::TextColored(last_daily >= 0 ? ImVec4(0.0f, 0.8f, 0.0f, 1.0f)
                                           : ImVec4(0.8f, 0.0f, 0.0f, 1.0f),
                           "Daily Return: %.2f%%", last_daily);

        // Count non-zero days and winning days
        auto non_zero_range =
            std::make_pair(std::find_if(day_percentage_changes.begin(),
                                        day_percentage_changes.end(),
                                        [](double x) { return x != 0.0; }),
                           day_percentage_changes.end());

        if (non_zero_range.first != day_percentage_changes.end()) {
            int active_days = std::count_if(day_percentage_changes.begin(),
                                            day_percentage_changes.end(),
                                            [](double x) { return x != 0.0; });
            int winning_days = std::count_if(day_percentage_changes.begin(),
                                             day_percentage_changes.end(),
                                             [](double x) { return x > 0; });

            double win_rate =
                active_days > 0 ? (winning_days * 100.0) / active_days : 0.0;

            auto [min_daily, max_daily] = std::minmax_element(
                non_zero_range.first, day_percentage_changes.end(),
                [](double a, double b) {
                    if (a == 0.0) return false;
                    if (b == 0.0) return true;
                    return a < b;
                });

            ImGui::Text("Daily Win Rate: %.1f%% (%d/%d)", win_rate,
                        winning_days, active_days);
            ImGui::NextColumn();
            ImGui::TextColored(ImVec4(0.0f, 0.8f, 0.0f, 1.0f),
                               "Best Day: +%.2f%%", *max_daily);
            ImGui::TextColored(ImVec4(0.8f, 0.0f, 0.0f, 1.0f),
                               "Worst Day: %.2f%%", *min_daily);
        } else {
            ImGui::Text("No active trading days yet");
        }
    }
    ImGui::Columns(1);

    // Monthly Statistics
    ImGui::Columns(2, "monthly_stats");
    if (!month_percentage_changes.empty()) {
        double last_monthly = month_percentage_changes.back();
        ImGui::TextColored(last_monthly >= 0 ? ImVec4(0.0f, 0.8f, 0.0f, 1.0f)
                                             : ImVec4(0.8f, 0.0f, 0.0f, 1.0f),
                           "Monthly Return: %.2f%%", last_monthly);

        auto non_zero_range =
            std::make_pair(std::find_if(month_percentage_changes.begin(),
                                        month_percentage_changes.end(),
                                        [](double x) { return x != 0.0; }),
                           month_percentage_changes.end());

        if (non_zero_range.first != month_percentage_changes.end()) {
            int active_months =
                std::count_if(month_percentage_changes.begin(),
                              month_percentage_changes.end(),
                              [](double x) { return x != 0.0; });
            int winning_months = std::count_if(month_percentage_changes.begin(),
                                               month_percentage_changes.end(),
                                               [](double x) { return x > 0; });

            double win_rate = active_months > 0
                                  ? (winning_months * 100.0) / active_months
                                  : 0.0;

            auto [min_monthly, max_monthly] = std::minmax_element(
                non_zero_range.first, month_percentage_changes.end(),
                [](double a, double b) {
                    if (a == 0.0) return false;
                    if (b == 0.0) return true;
                    return a < b;
                });

            ImGui::Text("Monthly Win Rate: %.1f%% (%d/%d)", win_rate,
                        winning_months, active_months);
            ImGui::NextColumn();
            ImGui::TextColored(ImVec4(0.0f, 0.8f, 0.0f, 1.0f),
                               "Best Month: +%.2f%%", *max_monthly);
            ImGui::TextColored(ImVec4(0.8f, 0.0f, 0.0f, 1.0f),
                               "Worst Month: %.2f%%", *min_monthly);
        } else {
            ImGui::Text("No active trading months yet");
        }
    }
    ImGui::Columns(1);

    // Yearly Statistics
    ImGui::Columns(2, "yearly_stats");
    if (!year_percentage_changes.empty()) {
        double last_yearly = year_percentage_changes.back();
        ImGui::TextColored(last_yearly >= 0 ? ImVec4(0.0f, 0.8f, 0.0f, 1.0f)
                                            : ImVec4(0.8f, 0.0f, 0.0f, 1.0f),
                           "Yearly Return: %.2f%%", last_yearly);

        int active_years = std::count_if(year_percentage_changes.begin(),
                                         year_percentage_changes.end(),
                                         [](double x) { return x != 0.0; });
        int winning_years = std::count_if(year_percentage_changes.begin(),
                                          year_percentage_changes.end(),
                                          [](double x) { return x > 0; });

        double win_rate =
            active_years > 0 ? (winning_years * 100.0) / active_years : 0.0;

        ImGui::Text("Yearly Win Rate: %.1f%% (%d/%d)", win_rate, winning_years,
                    active_years);
        ImGui::NextColumn();
        ImGui::TextColored(ImVec4(0.0f, 0.8f, 0.0f, 1.0f), "Best Year: +%.2f%%",
                           *std::max_element(year_percentage_changes.begin(),
                                             year_percentage_changes.end()));
        ImGui::TextColored(ImVec4(0.8f, 0.0f, 0.0f, 1.0f), "Worst Year: %.2f%%",
                           *std::min_element(year_percentage_changes.begin(),
                                             year_percentage_changes.end()));
    }
    ImGui::Columns(1);

    ImGui::Separator();
    ImGui::Text("Profit Statistics");

    ImGui::Columns(2, "profit_stats");
    ImGui::TextColored(total_profit >= 0 ? ImVec4(0.0f, 0.8f, 0.0f, 1.0f)
                                         : ImVec4(0.8f, 0.0f, 0.0f, 1.0f),
                       "Total P&L: $%.2f", total_profit);
    ImGui::TextColored(max_profit >= 0 ? ImVec4(0.0f, 0.8f, 0.0f, 1.0f)
                                       : ImVec4(0.8f, 0.0f, 0.0f, 1.0f),
                       "Max P&L: $%.2f", max_profit);
    ImGui::NextColumn();
    ImGui::TextColored(ImVec4(0.8f, 0.0f, 0.0f, 1.0f), "Max Drawdown: %.1f%%",
                       max_drawdown);
    ImGui::TextColored(total_funding_collected >= 0
                           ? ImVec4(0.0f, 0.8f, 0.0f, 1.0f)
                           : ImVec4(0.8f, 0.0f, 0.0f, 1.0f),
                       "Total Funding: $%.2f", total_funding_collected);
    ImGui::Text("Total Fill Volume: $%.2f", total_fill_volume_usd);
    ImGui::Columns(1);

    // Live vs Sim comparison
    if (!live_trades.empty()) {
        ImGui::Separator();
        ImGui::Text("Live vs Sim Comparison");

        int sim_count = 0, live_count = 0;
        double sim_total_pnl = 0, live_total_pnl = 0;
        double sim_total_fees = 0, live_total_fees = 0;
        int sim_winners = 0, live_winners = 0;
        int sim_closed = 0, live_closed = 0;
        double sim_entry_delay_sum = 0, live_entry_delay_sum = 0;
        int sim_entry_delay_count = 0, live_entry_delay_count = 0;
        double sim_entry_price_sum = 0, live_entry_price_sum = 0;
        double sim_entry_qty_sum = 0, live_entry_qty_sum = 0;
        double sim_exit_price_sum = 0, live_exit_price_sum = 0;
        double sim_exit_qty_sum = 0, live_exit_qty_sum = 0;

        for (const auto& [sym, sym_trades] : trades) {
            for (const auto& t : sym_trades) {
                sim_count++;
                sim_total_pnl += t.pnl.toDouble();
                sim_total_fees += t.fees.toDouble();
                if (t.pnl.toDouble() > 0) sim_winners++;
                if (t.close_time_ms > 0) sim_closed++;
                {
                    auto [avg_open, avg_close] =
                        t.get_open_and_close_price();
                    double op = avg_open.toDouble();
                    double cp = avg_close.toDouble();
                    double oq = t.open_quantity.toDouble();
                    double cq = t.closed_quantity.toDouble();
                    if (op > 0 && oq > 0) {
                        sim_entry_price_sum += op * oq;
                        sim_entry_qty_sum += oq;
                    }
                    if (t.close_time_ms > 0 && cq > 0) {
                        sim_exit_price_sum += cp * cq;
                        sim_exit_qty_sum += cq;
                    }
                }
                auto est_it = symbol_event_start_times.find(t.symbol);
                if (est_it != symbol_event_start_times.end() &&
                    est_it->second > 0 && t.open_time_ms > 0) {
                    double delay_s =
                        (t.open_time_ms - est_it->second) / 1000.0;
                    constexpr double max_delay_s = 15 * 24 * 3600.0;
                    if (delay_s > 0 && delay_s < max_delay_s) {
                        sim_entry_delay_sum += delay_s;
                        sim_entry_delay_count++;
                    }
                }
            }
        }
        for (const auto& [sym, sym_trades] : live_trades) {
            for (const auto& t : sym_trades) {
                live_count++;
                live_total_pnl += t.pnl.toDouble();
                live_total_fees += t.fees.toDouble();
                if (t.pnl.toDouble() > 0) live_winners++;
                if (t.close_time_ms > 0) live_closed++;
                {
                    double op = t.open_price.toDouble();
                    double cp = t.close_price.toDouble();
                    double oq = t.open_quantity.toDouble();
                    double cq = t.closed_quantity.toDouble();
                    if (op > 0 && oq > 0) {
                        live_entry_price_sum += op * oq;
                        live_entry_qty_sum += oq;
                    }
                    if (t.close_time_ms > 0 && cq > 0) {
                        live_exit_price_sum += cp * cq;
                        live_exit_qty_sum += cq;
                    }
                }
                auto est_it = symbol_event_start_times.find(t.symbol);
                if (est_it != symbol_event_start_times.end() &&
                    est_it->second > 0 && t.open_time_ms > 0) {
                    double delay_s =
                        (t.open_time_ms - est_it->second) / 1000.0;
                    constexpr double max_delay_s = 15 * 24 * 3600.0;
                    if (delay_s > 0 && delay_s < max_delay_s) {
                        live_entry_delay_sum += delay_s;
                        live_entry_delay_count++;
                    }
                }
            }
        }

        double sim_avg_pnl =
            sim_count > 0 ? sim_total_pnl / sim_count : 0;
        double live_avg_pnl =
            live_count > 0 ? live_total_pnl / live_count : 0;
        double sim_win_rate =
            sim_count > 0 ? (sim_winners * 100.0) / sim_count : 0;
        double live_win_rate =
            live_count > 0 ? (live_winners * 100.0) / live_count : 0;
        double sim_avg_entry_delay =
            sim_entry_delay_count > 0
                ? sim_entry_delay_sum / sim_entry_delay_count
                : 0;
        double live_avg_entry_delay =
            live_entry_delay_count > 0
                ? live_entry_delay_sum / live_entry_delay_count
                : 0;
        double sim_avg_entry_price =
            sim_entry_qty_sum > 0
                ? sim_entry_price_sum / sim_entry_qty_sum
                : 0;
        double live_avg_entry_price =
            live_entry_qty_sum > 0
                ? live_entry_price_sum / live_entry_qty_sum
                : 0;
        double sim_avg_exit_price =
            sim_exit_qty_sum > 0
                ? sim_exit_price_sum / sim_exit_qty_sum
                : 0;
        double live_avg_exit_price =
            live_exit_qty_sum > 0
                ? live_exit_price_sum / live_exit_qty_sum
                : 0;

        ImGui::Columns(3, "live_vs_sim");
        ImGui::Text("%s", "");
        ImGui::NextColumn();
        ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f), "SIM");
        ImGui::NextColumn();
        ImGui::TextColored(ImVec4(0.3f, 0.5f, 1.0f, 1.0f), "LIVE");
        ImGui::Columns(1);
        ImGui::Separator();

        ImGui::Columns(3, "live_vs_sim_data");

        ImGui::Text("Trades");
        ImGui::Text("Closed");
        ImGui::Text("Win Rate");
        ImGui::Text("Avg Entry Delay");
        ImGui::Text("Avg Entry Price");
        ImGui::Text("Avg Exit Price");
        ImGui::Text("Avg P&L");
        ImGui::Text("Total P&L");
        ImGui::Text("Total Fees");
        ImGui::NextColumn();

        ImGui::Text("%d", sim_count);
        ImGui::Text("%d", sim_closed);
        ImGui::Text("%.1f%%", sim_win_rate);
        ImGui::Text("%.1fs", sim_avg_entry_delay);
        ImGui::Text("$%.4f", sim_avg_entry_price);
        ImGui::Text("$%.4f", sim_avg_exit_price);
        ImGui::TextColored(sim_avg_pnl >= 0
                               ? ImVec4(0.0f, 0.8f, 0.0f, 1.0f)
                               : ImVec4(0.8f, 0.0f, 0.0f, 1.0f),
                           "$%.2f", sim_avg_pnl);
        ImGui::TextColored(sim_total_pnl >= 0
                               ? ImVec4(0.0f, 0.8f, 0.0f, 1.0f)
                               : ImVec4(0.8f, 0.0f, 0.0f, 1.0f),
                           "$%.2f", sim_total_pnl);
        ImGui::Text("$%.2f", sim_total_fees);
        ImGui::NextColumn();

        ImGui::Text("%d", live_count);
        ImGui::Text("%d", live_closed);
        ImGui::Text("%.1f%%", live_win_rate);
        ImGui::Text("%.1fs", live_avg_entry_delay);
        ImGui::Text("$%.4f", live_avg_entry_price);
        ImGui::Text("$%.4f", live_avg_exit_price);
        ImGui::TextColored(live_avg_pnl >= 0
                               ? ImVec4(0.0f, 0.8f, 0.0f, 1.0f)
                               : ImVec4(0.8f, 0.0f, 0.0f, 1.0f),
                           "$%.2f", live_avg_pnl);
        ImGui::TextColored(live_total_pnl >= 0
                               ? ImVec4(0.0f, 0.8f, 0.0f, 1.0f)
                               : ImVec4(0.8f, 0.0f, 0.0f, 1.0f),
                           "$%.2f", live_total_pnl);
        ImGui::Text("$%.2f", live_total_fees);
        ImGui::Columns(1);
    }

    end_pane();
}

}  // namespace Charting
