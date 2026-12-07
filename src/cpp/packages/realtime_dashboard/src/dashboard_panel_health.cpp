#include "realtime_dashboard/dashboard.h"

#include "realtime_dashboard/dashboard_format.h"
#include "realtime_dashboard/dashboard_layout.h"

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <iterator>

#include "datetime_utils.h"
#include "imgui.h"
#include "market_data/market_data_streams.h"
#include "market_data/state_machine_dispatcher.h"
#include "market_making/engine.h"

namespace Charting {
namespace {

bool is_problem(const MarketData::StreamStatus& s) {
    return !s.is_connected || s.is_stale;
}

ImVec4 stream_color(const MarketData::StreamStatus& s) {
    if (!s.is_connected) return Palette::bad;
    if (s.is_stale) return Palette::warn;
    if (s.is_held) return Palette::idle;
    return Palette::ok;
}

const char* stream_state(const MarketData::StreamStatus& s) {
    if (!s.is_connected) return "disconnected";
    if (s.is_stale) return "stale";
    if (s.is_held) return "held (venue closed)";
    return "live";
}

std::string venue_of(const MarketData::StreamStatus& s) {
    if (s.exchange_name.empty()) return "-";
    std::string venue = s.exchange_name;
    if (!s.market_type.empty()) venue += "/" + s.market_type;
    if (s.account_id.has_value()) {
        venue += " acct " + std::to_string(*s.account_id);
    }
    return venue;
}

ImVec4 state_machine_color(const StateMachineStatus& m) {
    if (!m.has_loaded_state) return Palette::bad;
    if (!m.is_fully_synced) return Palette::warn;
    if (!m.is_live_mode) return Palette::idle;
    return Palette::ok;
}

// Symbols are upper case, so the symbol match is a plain comparison.
bool matches(const MarketData::StreamStatus& s, const std::string& needle_lower,
             const std::string& needle_upper) {
    if (needle_lower.empty()) return true;
    if (Format::to_lower(s.key).find(needle_lower) != std::string::npos) {
        return true;
    }
    return std::find(s.symbols.begin(), s.symbols.end(), needle_upper) !=
           s.symbols.end();
}

}  // namespace

void Dashboard::poll_health() {
    if (!is_polling_mode) return;
    const auto now = std::chrono::steady_clock::now();
    if (now - last_health_poll_time_ <
        std::chrono::milliseconds(STATUS_POLL_INTERVAL_MS)) {
        return;
    }
    last_health_poll_time_ = now;

    auto statuses =
        MarketData::MarketDataStreams::get_instance().get_stream_statuses();
    std::function<std::vector<MarketData::StreamStatus>()> provider;
    {
        std::lock_guard<std::mutex> lock(provider_mutex_);
        provider = private_stream_status_provider_;
    }
    if (provider) {
        auto private_statuses = provider();
        statuses.insert(statuses.end(),
                        std::make_move_iterator(private_statuses.begin()),
                        std::make_move_iterator(private_statuses.end()));
    }

    std::vector<StateMachineStatus> machines;
    for (const auto& sm :
         MarketData::StateMachineDispatcher::get_instance().get_machines()) {
        if (sm) machines.push_back(to_state_machine_status(*sm));
    }
    std::sort(machines.begin(), machines.end(),
              [](const StateMachineStatus& a, const StateMachineStatus& b) {
                  return a.name < b.name;
              });

    std::lock_guard<std::mutex> lock(data_mutex);
    for (const auto& s : statuses) {
        auto& history = stream_rates_[s.key];
        if (s.sampled_at_ms == history.last_sampled_at_ms) continue;
        // A reconnect can replace the socket and restart its count.
        if (history.last_sampled_at_ms > 0 &&
            s.msg_count >= history.last_msg_count) {
            const double seconds =
                static_cast<double>(s.sampled_at_ms -
                                    history.last_sampled_at_ms) /
                1000.0;
            history.msgs_per_sec.push_back(static_cast<float>(
                static_cast<double>(s.msg_count - history.last_msg_count) /
                seconds));
            if (history.msgs_per_sec.size() > STREAM_RATE_SAMPLES) {
                history.msgs_per_sec.erase(history.msgs_per_sec.begin());
            }
        }
        history.last_msg_count = s.msg_count;
        history.last_sampled_at_ms = s.sampled_at_ms;
    }
    stream_statuses_ = std::move(statuses);
    state_machine_statuses_ = std::move(machines);
}

int Dashboard::count_stream_problems() const {
    return static_cast<int>(std::count_if(
        stream_statuses_.begin(), stream_statuses_.end(), is_problem));
}

void Dashboard::render_health_summary_panel() {
    begin_pane(PanelSlot::HealthSummary);

    int public_total = 0, public_ok = 0, private_total = 0, private_ok = 0;
    for (const auto& s : stream_statuses_) {
        (s.is_private ? private_total : public_total)++;
        if (!is_problem(s)) (s.is_private ? private_ok : public_ok)++;
    }
    const int sm_synced = static_cast<int>(std::count_if(
        state_machine_statuses_.begin(), state_machine_statuses_.end(),
        [](const StateMachineStatus& m) { return m.is_fully_synced; }));

    auto ratio = [](const char* label, int ok, int total) {
        ImGui::BeginGroup();
        ImGui::TextDisabled("%s", label);
        const ImVec4 color = total == 0    ? Palette::muted
                             : ok == total ? Palette::ok
                                           : Palette::bad;
        ImGui::TextColored(color, "%d / %d", ok, total);
        ImGui::EndGroup();
        ImGui::SameLine(0.0f, 48.0f);
    };
    ratio("Public streams up", public_ok, public_total);
    ratio("Private streams up", private_ok, private_total);
    ratio("State machines synced", sm_synced,
          static_cast<int>(state_machine_statuses_.size()));

    ImGui::BeginGroup();
    ImGui::TextDisabled("Engine");
    if (engine_health_) {
        ImGui::Text("event queue %d   log queue %d   RSS %.2f GB   %.0f events/s",
                    engine_health_->market_events_queue_size,
                    engine_health_->trading_logs_queue_size,
                    static_cast<double>(engine_health_->mem_rss_bytes) / 1e9,
                    engine_events_per_sec_);
        ImGui::SameLine();
        ImGui::TextDisabled(
            "(%s ago)",
            Format::age_ms(DatetimeUtils::get_current_time_ms() -
                           engine_health_at_ms_)
                .c_str());
    } else {
        ImGui::TextDisabled("waiting for first engine health tick (10s)");
    }
    ImGui::EndGroup();

    end_pane();
}

void Dashboard::render_streams_panel() {
    begin_pane(PanelSlot::Streams);

    static char filter[64] = "";
    ImGui::Checkbox("Problems only", &streams_problems_only_);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(260.0f);
    ImGui::InputText("Filter (key or exact symbol)##streams", filter,
                     sizeof(filter));

    if (stream_statuses_.empty()) {
        ImGui::TextDisabled(
            "No stream status yet; the first health pass runs once streams "
            "have started");
        end_pane();
        return;
    }

    const std::string needle = Format::to_lower(filter);
    std::string needle_upper = filter;
    std::transform(needle_upper.begin(), needle_upper.end(),
                   needle_upper.begin(),
                   [](unsigned char c) { return std::toupper(c); });
    std::vector<size_t> visible;
    for (size_t i = 0; i < stream_statuses_.size(); i++) {
        const auto& s = stream_statuses_[i];
        if (streams_problems_only_ && !is_problem(s)) continue;
        if (!matches(s, needle, needle_upper)) continue;
        visible.push_back(i);
    }
    std::sort(visible.begin(), visible.end(), [&](size_t a, size_t b) {
        const auto& sa = stream_statuses_[a];
        const auto& sb = stream_statuses_[b];
        if (is_problem(sa) != is_problem(sb)) return is_problem(sa);
        if (sa.is_private != sb.is_private) return sa.is_private;
        return sa.key < sb.key;
    });

    ImGui::Text("%zu / %zu streams", visible.size(), stream_statuses_.size());

    const long long now_ms = DatetimeUtils::get_current_time_ms();
    if (ImGui::BeginTable("streams_table", 9,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_ScrollY |
                              ImGuiTableFlags_Resizable)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("##state", ImGuiTableColumnFlags_WidthFixed,
                                ImGui::GetTextLineHeight());
        ImGui::TableSetupColumn("Stream");
        ImGui::TableSetupColumn("Venue");
        ImGui::TableSetupColumn("Symbols");
        ImGui::TableSetupColumn("msg/s");
        ImGui::TableSetupColumn("Rate", ImGuiTableColumnFlags_WidthFixed,
                                130.0f);
        ImGui::TableSetupColumn("Last msg");
        ImGui::TableSetupColumn("Disc/Reconn/Forced");
        ImGui::TableSetupColumn("Host");
        ImGui::TableHeadersRow();

        for (const size_t idx : visible) {
            const auto& s = stream_statuses_[idx];
            ImGui::TableNextRow();
            ImGui::PushID(s.key.c_str());

            ImGui::TableSetColumnIndex(0);
            status_dot(stream_color(s));
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s%s%s", stream_state(s),
                                  s.disconnect_reason.empty() ? "" : ": ",
                                  s.disconnect_reason.c_str());
            }

            ImGui::TableSetColumnIndex(1);
            ImGui::Text("%s%s", s.stream_type.c_str(),
                        s.is_private ? " [private]" : "");

            ImGui::TableSetColumnIndex(2);
            ImGui::TextUnformatted(venue_of(s).c_str());

            ImGui::TableSetColumnIndex(3);
            if (s.symbols.empty()) {
                ImGui::TextDisabled("-");
            } else {
                ImGui::Text("%zu", s.symbols.size());
                if (ImGui::IsItemHovered()) {
                    ImGui::BeginTooltip();
                    ImGui::PushTextWrapPos(480.0f);
                    std::string joined;
                    for (const auto& symbol : s.symbols) {
                        if (!joined.empty()) joined += ", ";
                        joined += symbol;
                    }
                    ImGui::TextUnformatted(joined.c_str());
                    ImGui::PopTextWrapPos();
                    ImGui::EndTooltip();
                }
            }

            const auto rate_it = stream_rates_.find(s.key);
            const std::vector<float>* rates =
                rate_it == stream_rates_.end() ? nullptr
                                               : &rate_it->second.msgs_per_sec;
            ImGui::TableSetColumnIndex(4);
            if (rates && !rates->empty()) {
                ImGui::Text("%.1f", rates->back());
            } else {
                ImGui::TextDisabled("-");
            }

            ImGui::TableSetColumnIndex(5);
            if (rates && rates->size() > 1) {
                ImGui::PlotLines("##rate", rates->data(),
                                 static_cast<int>(rates->size()), 0, nullptr,
                                 0.0f, FLT_MAX,
                                 ImVec2(-1.0f, ImGui::GetTextLineHeight()));
            }

            ImGui::TableSetColumnIndex(6);
            if (!s.is_connected && s.disconnected_for_ms > 0) {
                ImGui::TextColored(
                    Palette::bad, "down %s",
                    Format::age_ms(s.disconnected_for_ms).c_str());
            } else {
                // Public statuses are up to 5s old; age them to now.
                const long long age_ms =
                    s.last_msg_age_ms + (now_ms - s.sampled_at_ms);
                ImGui::TextColored(s.is_stale ? Palette::warn : Palette::muted,
                                   "%s", Format::age_ms(age_ms).c_str());
            }

            ImGui::TableSetColumnIndex(7);
            if (s.is_private) {
                ImGui::TextDisabled("-");
            } else {
                ImGui::Text("%d / %d / %d", s.disconnects, s.reconnects,
                            s.forced_disconnects);
            }

            ImGui::TableSetColumnIndex(8);
            ImGui::TextDisabled("%s", s.host.c_str());

            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    end_pane();
}

void Dashboard::render_state_machines_panel() {
    begin_pane(PanelSlot::StateMachines);

    if (state_machine_statuses_.empty()) {
        ImGui::TextDisabled("No state machines registered");
        end_pane();
        return;
    }

    const long long now_ms = DatetimeUtils::get_current_time_ms();
    if (ImGui::BeginTable("state_machines_table", 5,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_ScrollY |
                              ImGuiTableFlags_Resizable)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("##state", ImGuiTableColumnFlags_WidthFixed,
                                ImGui::GetTextLineHeight());
        ImGui::TableSetupColumn("Name");
        ImGui::TableSetupColumn("Mode");
        ImGui::TableSetupColumn("Deps synced");
        ImGui::TableSetupColumn("Latest event");
        ImGui::TableHeadersRow();

        for (const auto& m : state_machine_statuses_) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            status_dot(state_machine_color(m));

            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(m.name.c_str());

            ImGui::TableSetColumnIndex(2);
            ImGui::TextUnformatted(!m.has_loaded_state ? "not loaded"
                                   : m.is_live_mode    ? "live"
                                                       : "syncing");

            ImGui::TableSetColumnIndex(3);
            ImGui::Text("%d / %d", m.synced_deps, m.total_deps);

            ImGui::TableSetColumnIndex(4);
            if (m.latest_event_ts_ms > 0) {
                ImGui::TextUnformatted(
                    Format::age_ms(now_ms - m.latest_event_ts_ms).c_str());
            } else {
                ImGui::TextDisabled("-");
            }
        }
        ImGui::EndTable();
    }

    end_pane();
}

}  // namespace Charting
