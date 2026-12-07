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

void Dashboard::render_equity_curve() {

        begin_pane(PanelSlot::EquityCurve);

    ImGui::Checkbox("Show Inventory", &show_inventory);
    ImGui::SameLine();
    ImGui::Checkbox("Show Buy & Hold", &show_buy_and_hold);
    ImGui::SameLine();
    ImGui::Checkbox("Show Drawdown", &show_drawdown);
    ImGui::SameLine();
    ImGui::Checkbox("Auto-Fit X", &auto_fit_x);
    ImGui::Separator();

    if (timestamps.empty() || snapshots.empty() || nav_values.empty()) {
        ImGui::TextUnformatted("Waiting for equity data...");
        end_pane();
        return;
    }

    if (ImPlot::BeginPlot("Returns Comparison", ImVec2(-1, 400))) {
        ImPlot::SetupAxis(ImAxis_X1, "Date");
        ImPlot::SetupAxis(ImAxis_Y1, "Return (%)");

        ImPlot::SetupAxisFormat(ImAxis_X1, "%Y-%m-%d");
        ImPlot::SetupAxisScale(ImAxis_X1, ImPlotScale_Time);
        ImPlot::SetupAxisFormat(ImAxis_Y1, "%.1f%%");

        if (show_inventory) {
            ImPlot::SetupAxis(ImAxis_Y2, "Inventory Ratio");
            ImPlot::SetupAxisFormat(ImAxis_Y2, "%.2f");
            ImPlot::SetupAxisLimits(ImAxis_Y2, 0, 10.0, ImGuiCond_Always);
        }

        if (show_drawdown) {
            ImPlot::SetupAxis(ImAxis_Y3, "Drawdown (%)");
            ImPlot::SetupAxisFormat(ImAxis_Y3, "%.1f%%");
            ImPlot::SetupAxisLimits(ImAxis_Y3, 0.0, 100.0, ImGuiCond_Always);
        }

        ImPlot::SetupLegend(ImPlotLocation_NorthWest);

        std::vector<double> plot_times(timestamps.size());
        std::vector<double> nav_returns(timestamps.size());
        std::vector<double> rebate_returns(timestamps.size());
        std::vector<double> bh_returns(timestamps.size());

        for (size_t i = 0; i < timestamps.size(); ++i) {
            plot_times[i] = snapshots[i].timestamp_ms / 1000.0;
            nav_returns[i] = ((nav_values[i] / nav_values[0]) - 1.0) * 100;
            if (show_rebates_curve && !nav_values_with_rebates.empty()) {
                rebate_returns[i] =
                    ((nav_values_with_rebates[i] / nav_values_with_rebates[0]) -
                     1.0) *
                    100;
            }
            if (show_buy_and_hold && !buy_and_hold_returns.empty()) {
                bh_returns[i] =
                    ((buy_and_hold_returns[i] / buy_and_hold_returns[0]) -
                     1.0) *
                    100;
            }
        }

        double max_return =
            *std::max_element(nav_returns.begin(), nav_returns.end());
        double min_return =
            *std::min_element(nav_returns.begin(), nav_returns.end());
        if (show_rebates_curve && !rebate_returns.empty()) {
            max_return =
                std::max(max_return, *std::max_element(rebate_returns.begin(),
                                                       rebate_returns.end()));
            min_return =
                std::min(min_return, *std::min_element(rebate_returns.begin(),
                                                       rebate_returns.end()));
        }
        if (show_buy_and_hold && !bh_returns.empty()) {
            max_return = std::max(
                max_return,
                *std::max_element(bh_returns.begin(), bh_returns.end()));
            min_return = std::min(
                min_return,
                *std::min_element(bh_returns.begin(), bh_returns.end()));
        }
        double span = std::max(max_return - min_return, 1.0);
        double return_padding = span * 0.05;

        constexpr double kOneYearSeconds = 365.0 * 86400.0;
        const double x_min = plot_times.front();
        const double x_max =
            std::max(plot_times.back(), x_min + kOneYearSeconds);
        ImPlot::SetupAxisLimits(
            ImAxis_X1, x_min, x_max,
            auto_fit_x ? ImGuiCond_Always : ImGuiCond_Once);

        ImPlot::SetupAxisLimits(ImAxis_Y1, min_return - return_padding,
                                max_return + return_padding, ImGuiCond_Always);

        if (show_inventory) {
            std::vector<double> long_ratios(timestamps.size());
            std::vector<double> short_ratios(timestamps.size());

            for (size_t i = 0; i < timestamps.size(); ++i) {
                long_ratios[i] = long_exposures[i] / nav_values[i];
                short_ratios[i] = short_exposures[i] / nav_values[i];

                max_long_ratio = std::max(max_long_ratio, long_ratios[i]);
                max_short_ratio = std::max(max_short_ratio, short_ratios[i]);
            }

            ImPlot::SetAxis(ImAxis_Y2);
            ImPlot::SetNextLineStyle(ImVec4(0.0f, 0.8f, 0.0f, 0.5f), 1.5f);
            ImPlot::PlotLine("Long Ratio", plot_times.data(),
                             long_ratios.data(), timestamps.size());

            ImPlot::SetNextLineStyle(ImVec4(1.0f, 0.0f, 0.0f, 0.5f), 1.5f);
            ImPlot::PlotLine("Short Ratio", plot_times.data(),
                             short_ratios.data(), timestamps.size());
        }

        if (show_drawdown) {
            drawdowns.resize(timestamps.size());
            double running_max = nav_values[0];
            max_drawdown = 0.0;

            for (size_t i = 0; i < timestamps.size(); ++i) {
                running_max = std::max(running_max, nav_values[i]);
                double drawdown = ((nav_values[i] / running_max) - 1.0) * -100;
                drawdowns[i] = drawdown;
                max_drawdown = std::max(max_drawdown, drawdown);
            }

            ImPlot::SetAxis(ImAxis_Y3);
            ImPlot::SetNextLineStyle(ImVec4(0.8f, 0.3f, 0.3f, 0.8f), 1.5f);
            ImPlot::PlotLine("Drawdown", plot_times.data(), drawdowns.data(),
                             timestamps.size());
        }

        ImPlot::SetAxis(ImAxis_Y1);

        ImPlot::SetNextLineStyle(ImVec4(0.0f, 0.5f, 1.0f, 1.0f), 2.0f);
        ImPlot::PlotLine("Strategy", plot_times.data(), nav_returns.data(),
                         timestamps.size());

        if (show_rebates_curve && !nav_values_with_rebates.empty()) {
            ImPlot::SetNextLineStyle(ImVec4(0.0f, 0.8f, 0.2f, 1.0f), 2.0f);
            ImPlot::PlotLine("Strategy + Rebates", plot_times.data(),
                             rebate_returns.data(), timestamps.size());
        }

        if (show_buy_and_hold) {
            ImPlot::SetNextLineStyle(ImVec4(1.0f, 0.4f, 0.0f, 1.0f), 2.0f);
            ImPlot::PlotLine("Buy & Hold", plot_times.data(), bh_returns.data(),
                             timestamps.size());
        }

        ImPlot::EndPlot();
    }

    end_pane();
}

void Dashboard::render_period_returns() {

        begin_pane(PanelSlot::PeriodReturns);

    // Daily Returns
    if (ImPlot::BeginPlot(
            "Daily Returns",
            ImVec2(-1, 300))) {  // Increased height from 200 to 300
        ImPlot::SetupAxis(ImAxis_X1, "Date");
        ImPlot::SetupAxis(ImAxis_Y1, "Return (%)");
        ImPlot::SetupAxisFormat(ImAxis_X1, "%Y-%m-%d");
        ImPlot::SetupAxisScale(ImAxis_X1, ImPlotScale_Time);
        ImPlot::SetupAxisFormat(ImAxis_Y1, "%.1f%%");

        if (!day_percentage_changes.empty() && !snapshots.empty()) {
            constexpr double kOneDaySeconds = 24.0 * 60.0 * 60.0;
            constexpr double kOneYearSeconds = 365.0 * kOneDaySeconds;

            const size_t n = day_percentage_changes.size();
            std::vector<double> times(n);
            std::vector<double> positive_returns(n, 0.0);
            std::vector<double> negative_returns(n, 0.0);

            // Anchor bars to fixed UTC noon per calendar day so intraday
            // ticks never shift historical bars horizontally.
            const long long curr_sec = snapshots.back().timestamp_ms / 1000;
            const double latest_day_center =
                static_cast<double>((curr_sec / 86400) * 86400 + 43200);

            double max_abs_ret = 0.5;
            for (size_t i = 0; i < n; ++i) {
                const size_t days_ago = n - 1 - i;
                times[i] =
                    latest_day_center - static_cast<double>(days_ago) * kOneDaySeconds;
                const double return_val = day_percentage_changes[i];
                if (!std::isfinite(return_val)) continue;
                if (return_val > 0.0) {
                    positive_returns[i] = return_val;
                } else if (return_val < 0.0) {
                    negative_returns[i] = return_val;
                }
                max_abs_ret = std::max(max_abs_ret, std::abs(return_val));
            }

            const double x_min = times.front() - kOneDaySeconds;
            const double x_max =
                std::max(times.back() + kOneDaySeconds, x_min + kOneYearSeconds);
            ImPlot::SetupAxisLimits(
                ImAxis_X1, x_min, x_max,
                auto_fit_x ? ImGuiCond_Always : ImGuiCond_Once);
            const double y_lim = std::min(max_abs_ret, 100.0) * 1.15;
            ImPlot::SetupAxisLimits(ImAxis_Y1, -y_lim, y_lim, ImGuiCond_Always);

            const double bar_width = kOneDaySeconds * 0.8;

            ImPlot::SetNextFillStyle(ImVec4(0.0f, 0.8f, 0.0f, 1.0f));
            ImPlot::PlotBars("##Positive", times.data(),
                             positive_returns.data(), times.size(), bar_width);

            ImPlot::SetNextFillStyle(ImVec4(0.8f, 0.0f, 0.0f, 1.0f));
            ImPlot::PlotBars("##Negative", times.data(),
                             negative_returns.data(), times.size(), bar_width);
        }
        ImPlot::EndPlot();
    }

    end_pane();
}

}  // namespace Charting
