#include "realtime_dashboard/dashboard_format.h"

#ifndef DISABLE_VISUALIZATION

#include <algorithm>
#include <cctype>
#include <ctime>

#include "datetime_utils.h"

namespace Charting::Format {

std::string to_lower(const std::string& value) {
    std::string out = value;
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return out;
}

std::string interval_ms(long long interval_ms) {
    if (interval_ms <= 0) return "-";
    if (interval_ms % 86400000 == 0)
        return std::to_string(interval_ms / 86400000) + "d";
    if (interval_ms % 3600000 == 0)
        return std::to_string(interval_ms / 3600000) + "h";
    if (interval_ms % 60000 == 0)
        return std::to_string(interval_ms / 60000) + "m";
    if (interval_ms % 1000 == 0)
        return std::to_string(interval_ms / 1000) + "s";
    return std::to_string(interval_ms) + "ms";
}

std::string utc_ms(long long timestamp_ms) {
    if (timestamp_ms <= 0) return "-";
    std::time_t seconds = static_cast<std::time_t>(timestamp_ms / 1000);
    std::tm tm{};
    gmtime_r(&seconds, &tm);
    char buffer[32];
    strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S", &tm);
    return std::string(buffer);
}

std::string age_ms(long long age_ms) {
    if (age_ms < 0) return "-";
    long long seconds = age_ms / 1000;
    if (seconds < 90) return std::to_string(seconds) + "s";
    long long minutes = seconds / 60;
    if (minutes < 90) return std::to_string(minutes) + "m";
    long long hours = minutes / 60;
    if (hours < 48) return std::to_string(hours) + "h";
    return std::to_string(hours / 24) + "d";
}

std::string order_age(long long create_ts, long long now_ts) {
    if (create_ts <= 0 || now_ts <= 0) return "-";
    long long diff_ms = now_ts - create_ts;
    if (diff_ms < 0) return "-";
    long long secs = diff_ms / 1000;
    if (secs < 60) return std::to_string(secs) + "s";
    long long mins = secs / 60;
    if (mins < 60)
        return std::to_string(mins) + "m " + std::to_string(secs % 60) + "s";
    long long hrs = mins / 60;
    return std::to_string(hrs) + "h " + std::to_string(mins % 60) + "m";
}

std::string order_created_time(long long create_ts) {
    if (create_ts <= 0) return "-";
    return TimeUtils::ms_to_timestamptz(create_ts);
}

}  // namespace Charting::Format

#endif
