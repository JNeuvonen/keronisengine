#include "realtime_dashboard/dashboard_layout.h"

#ifndef DISABLE_VISUALIZATION

namespace Charting {
namespace {

struct Rect {
    float x, y, w, h;  // fractions of the tab's content region
};

const char* slot_title(PanelSlot slot) {
    switch (slot) {
        case PanelSlot::Controls:          return "Controls";
        case PanelSlot::Statistics:        return "Statistics";
        case PanelSlot::EquityCurve:       return "Equity";
        case PanelSlot::PeriodReturns:     return "Period Returns";
        case PanelSlot::Inventories:       return "Inventories & Balances";
        case PanelSlot::Orders:            return "Orders";
        case PanelSlot::ActiveOrderbook:   return "Active Orders";
        case PanelSlot::Trades:            return "Trades";
        case PanelSlot::StrategyList:      return "Strategies";
        case PanelSlot::StrategyDetail:    return "Strategy Detail";
        case PanelSlot::Signals:           return "Active Signals";
        case PanelSlot::HealthSummary:     return "Health";
        case PanelSlot::Streams:           return "Streams";
        case PanelSlot::StateMachines:     return "State Machines";
        case PanelSlot::Datasets:          return "Market Data Datasets";
    }
    return "Panel";
}

// Each tab lays out only its own panels, so fractions are of that tab.
Rect slot_rect(PanelSlot slot) {
    switch (slot) {
        // Overview: stats rail on the left, the two charts stacked centre-right.
        // Controls is sized for BACKTEST mode, which carries two 200x40 buttons
        // and a separator; live mode only needs two lines and leaves slack.
        // Statistics is the width driver on this rail -- its header and the
        // quote-asset-volume row were both truncating at 0.22.
        case PanelSlot::Controls:          return {0.00f, 0.00f, 0.27f, 0.24f};
        case PanelSlot::Statistics:        return {0.00f, 0.24f, 0.27f, 0.76f};
        case PanelSlot::EquityCurve:       return {0.27f, 0.00f, 0.73f, 0.60f};
        case PanelSlot::PeriodReturns:     return {0.27f, 0.60f, 0.73f, 0.40f};
        // Positions: four quadrants.
        case PanelSlot::Inventories:       return {0.00f, 0.00f, 0.50f, 0.50f};
        case PanelSlot::Orders:            return {0.50f, 0.00f, 0.50f, 0.50f};
        case PanelSlot::ActiveOrderbook:   return {0.00f, 0.50f, 0.50f, 0.50f};
        case PanelSlot::Trades:            return {0.50f, 0.50f, 0.50f, 0.50f};
        // Strategies: list beside the selected strategy's detail.
        case PanelSlot::StrategyList:      return {0.00f, 0.00f, 0.35f, 1.00f};
        case PanelSlot::StrategyDetail:    return {0.35f, 0.00f, 0.65f, 1.00f};
        case PanelSlot::Signals:           return {0.00f, 0.00f, 1.00f, 1.00f};
        // Health: summary strip over streams beside state machines.
        case PanelSlot::HealthSummary:     return {0.00f, 0.00f, 1.00f, 0.14f};
        case PanelSlot::Streams:           return {0.00f, 0.14f, 0.65f, 0.86f};
        case PanelSlot::StateMachines:     return {0.65f, 0.14f, 0.35f, 0.86f};
        // Data: one pane, the whole tab.
        case PanelSlot::Datasets:          return {0.00f, 0.00f, 1.00f, 1.00f};
    }
    return {0.0f, 0.0f, 1.0f, 1.0f};
}

ImVec2 g_tab_origin{0.0f, 0.0f};
ImVec2 g_tab_avail{0.0f, 0.0f};

}  // namespace

void begin_tab_content() {
    g_tab_origin = ImGui::GetCursorPos();
    g_tab_avail = ImGui::GetContentRegionAvail();
}

DashTab tab_of(PanelSlot slot) {
    switch (slot) {
        case PanelSlot::Controls:
        case PanelSlot::Statistics:
        case PanelSlot::EquityCurve:
        case PanelSlot::PeriodReturns:     return DashTab::Overview;
        case PanelSlot::Inventories:
        case PanelSlot::Orders:
        case PanelSlot::ActiveOrderbook:
        case PanelSlot::Trades:            return DashTab::Positions;
        case PanelSlot::StrategyList:
        case PanelSlot::StrategyDetail:    return DashTab::Strategies;
        case PanelSlot::Signals:           return DashTab::Signals;
        case PanelSlot::HealthSummary:
        case PanelSlot::Streams:
        case PanelSlot::StateMachines:     return DashTab::Health;
        case PanelSlot::Datasets:          return DashTab::Data;
    }
    return DashTab::Overview;
}

void status_dot(const ImVec4& color) {
    const float size = ImGui::GetTextLineHeight();
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddCircleFilled(
        ImVec2(pos.x + size * 0.5f, pos.y + size * 0.5f), size * 0.3f,
        ImGui::GetColorU32(color));
    ImGui::Dummy(ImVec2(size, size));
}

void begin_pane(PanelSlot slot) {
    const Rect r = slot_rect(slot);
    ImGui::SetCursorPos(ImVec2(g_tab_origin.x + g_tab_avail.x * r.x,
                               g_tab_origin.y + g_tab_avail.y * r.y));
    ImGui::BeginChild(slot_title(slot),
                      ImVec2(g_tab_avail.x * r.w, g_tab_avail.y * r.h),
                      ImGuiChildFlags_Borders);
    ImGui::SeparatorText(slot_title(slot));
}

void end_pane() { ImGui::EndChild(); }

}  // namespace Charting

#endif
