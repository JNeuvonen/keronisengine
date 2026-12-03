#include "market_data/offline_bar_generator.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>

#include "market_data/bar_aggregator.h"
#include "market_data/config.h"
#include "market_data/ohlcv_bar_meta.h"
#include "market_data/ohlcv_dataset.h"

namespace fs = std::filesystem;

namespace MarketData {
namespace {

std::string trim(const std::string& s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return "";
    const auto last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

long long parse_positive_ll(const std::string& s, const std::string& context) {
    if (s.empty() || s[0] == '-' || s[0] == '+') {
        throw std::invalid_argument("Invalid " + context + ": " + s);
    }
    std::size_t pos = 0;
    long long val = 0;
    try {
        val = std::stoll(s, &pos);
    } catch (const std::exception&) {
        throw std::invalid_argument("Invalid " + context + ": " + s);
    }
    if (pos != s.size() || val <= 0) {
        throw std::invalid_argument("Invalid " + context + ": " + s);
    }
    return val;
}

long long parse_time_ms(const std::string& value) {
    if (value.empty()) {
        throw std::invalid_argument("Empty time duration in --bar time:<dur>");
    }

    auto parse_with_suffix = [&](const std::string& suffix,
                                 long long multiplier) -> long long {
        const std::string num =
            value.substr(0, value.size() - suffix.size());
        const long long n = parse_positive_ll(num, "time duration");
        if (n > std::numeric_limits<long long>::max() / multiplier) {
            throw std::invalid_argument("Time duration overflows int64: " +
                                        value);
        }
        return n * multiplier;
    };

    if (value.size() > 2 && value.ends_with("ms")) {
        return parse_with_suffix("ms", 1);
    }
    if (value.size() > 1 && value.ends_with("s")) {
        return parse_with_suffix("s", 1000);
    }
    if (value.size() > 1 && value.ends_with("m")) {
        return parse_with_suffix("m", 60LL * 1000);
    }
    if (value.size() > 1 && value.ends_with("h")) {
        return parse_with_suffix("h", 60LL * 60 * 1000);
    }
    if (value.size() > 1 && value.ends_with("d")) {
        return parse_with_suffix("d", 24LL * 60 * 60 * 1000);
    }
    return parse_positive_ll(value, "time duration (ms)");
}

void validate_start_date(const std::string& date) {
    int y = 0, mo = 0, d = 0;
    char extra = '\0';
    if (date.size() != 10 ||
        std::sscanf(date.c_str(), "%4d-%2d-%2d%c", &y, &mo, &d, &extra) != 3 ||
        y < 1970 || mo < 1 || mo > 12 || d < 1 || d > 31) {
        throw std::invalid_argument(
            "Invalid --start date '" + date + "' (expected YYYY-MM-DD)");
    }
}

struct ScopedEnvOverride {
    std::string name;
    bool had_prev = false;
    std::string prev_value;
    bool active = false;

    ScopedEnvOverride(std::string key, const std::string& value)
        : name(std::move(key)) {
        if (value.empty()) return;
        if (const char* cur = std::getenv(name.c_str())) {
            had_prev = true;
            prev_value = cur;
        }
        setenv(name.c_str(), value.c_str(), 1);
        active = true;
    }

    ~ScopedEnvOverride() {
        if (!active) return;
        if (had_prev) {
            setenv(name.c_str(), prev_value.c_str(), 1);
        } else {
            unsetenv(name.c_str());
        }
    }
};

struct AggregatorResetGuard {
    BarAggregator& aggregator;
    ~AggregatorResetGuard() { aggregator.remove_all_ohlcv_datasets(); }
};

}  // namespace

BarClosePolicy parse_bar_policy_spec(const std::string& spec) {
    const auto colon = spec.find(':');
    if (colon == std::string::npos || colon == 0 ||
        colon + 1 >= spec.size()) {
        throw std::invalid_argument(
            "Invalid --bar spec '" + spec +
            "' (expected time:<dur>, dollar:<amount>, or tick:<count>)");
    }

    const std::string kind = spec.substr(0, colon);
    const std::string val = spec.substr(colon + 1);

    if (kind == "time") {
        const long long ms = parse_time_ms(val);
        return BarClosePolicy::create(false, false, true, false, 0, 0.0, ms);
    }

    if (kind == "dollar") {
        std::size_t pos = 0;
        double amount = 0.0;
        try {
            amount = std::stod(val, &pos);
        } catch (const std::exception&) {
            throw std::invalid_argument("Invalid dollar bar amount: " + val);
        }
        if (pos != val.size() || !std::isfinite(amount) || amount <= 0.0) {
            throw std::invalid_argument("Invalid dollar bar amount: " + val);
        }
        return BarClosePolicy::create(true, false, false, false, 0, amount, 0);
    }

    if (kind == "tick") {
        const long long count = parse_positive_ll(val, "tick bar count");
        if (count > std::numeric_limits<int>::max()) {
            throw std::invalid_argument("Tick bar count overflows int: " + val);
        }
        return BarClosePolicy::create(false, true, false, false,
                                      static_cast<int>(count), 0.0, 0);
    }

    throw std::invalid_argument(
        "Unknown bar type '" + kind + "' in '" + spec +
        "' (expected time, dollar, or tick)");
}

std::string offline_bar_generator_usage() {
    return "Usage:\n"
           "  DATA_DIR_ROOT=/path/to/data create_bars --exchange <name> "
           "--market <type> --bar <spec> [options]\n"
           "\n"
           "Required:\n"
           "  --exchange <name>     Exchange name (e.g. binance, polygon, "
           "hyperliquid)\n"
           "  --market <type>       Market type (e.g. spot, swap, stock)\n"
           "  --bar <spec>          Bar close policy (repeatable):\n"
           "                          time:<ms|100ms|1s|5s|1m|15m|1h|1d>\n"
           "                          dollar:<amount>  (e.g. dollar:100000)\n"
           "                          tick:<count>     (e.g. tick:500)\n"
           "\n"
           "Optional:\n"
           "  --symbols <a,b,c>     Comma-separated symbols (default: all "
           "symbol dirs under\n"
           "                        "
           "$DATA_DIR_ROOT/raw/trades/<exchange>/<market>/)\n"
           "  --start <YYYY-MM-DD>  Override backfill start date\n"
           "  --help, -h            Show this help message\n";
}

OfflineBarGeneratorConfig parse_offline_bar_generator_args(int argc,
                                                           char* argv[]) {
    OfflineBarGeneratorConfig cfg;

    auto require_value = [&](int& i, const std::string& flag) -> std::string {
        if (i + 1 >= argc) {
            throw std::invalid_argument("Missing value for " + flag);
        }
        return argv[++i];
    };

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            cfg.show_help = true;
            return cfg;
        } else if (arg == "--exchange") {
            cfg.exchange = require_value(i, arg);
        } else if (arg == "--market") {
            cfg.market_type = require_value(i, arg);
        } else if (arg == "--bar") {
            cfg.bar_policies.push_back(
                parse_bar_policy_spec(require_value(i, arg)));
        } else if (arg == "--symbols") {
            std::stringstream ss(require_value(i, arg));
            std::string tok;
            while (std::getline(ss, tok, ',')) {
                tok = trim(tok);
                if (!tok.empty()) cfg.symbols.push_back(tok);
            }
        } else if (arg == "--start") {
            cfg.start_date = require_value(i, arg);
            validate_start_date(cfg.start_date);
        } else {
            throw std::invalid_argument("Unknown argument: " + arg);
        }
    }

    if (cfg.exchange.empty()) {
        throw std::invalid_argument("Missing required flag: --exchange");
    }
    if (cfg.market_type.empty()) {
        throw std::invalid_argument("Missing required flag: --market");
    }
    if (cfg.bar_policies.empty()) {
        throw std::invalid_argument(
            "Missing required flag: --bar (specify at least one)");
    }

    return cfg;
}

std::vector<std::string> discover_raw_trade_symbols(
    const std::string& data_dir_root, const std::string& exchange,
    const std::string& market_type) {
    const fs::path trades_dir =
        fs::path(data_dir_root) / "raw" / "trades" / exchange / market_type;
    if (!fs::exists(trades_dir) || !fs::is_directory(trades_dir)) {
        throw std::runtime_error("Raw trades directory does not exist: " +
                                 trades_dir.string());
    }

    std::vector<std::string> symbols;
    for (const auto& entry : fs::directory_iterator(trades_dir)) {
        if (!entry.is_directory()) continue;
        const std::string name = entry.path().filename().string();
        if (name.empty() || name[0] == '.') continue;
        symbols.push_back(name);
    }
    std::sort(symbols.begin(), symbols.end());
    return symbols;
}

std::size_t run_offline_bar_generator(const OfflineBarGeneratorConfig& config) {
    const std::string data_dir_root =
        Config::getInstance().get_data_dir_root();
    if (!fs::exists(data_dir_root)) {
        throw std::runtime_error("DATA_DIR_ROOT does not exist: " +
                                 data_dir_root);
    }

    const std::vector<std::string> symbols =
        config.symbols.empty()
            ? discover_raw_trade_symbols(data_dir_root, config.exchange,
                                         config.market_type)
            : config.symbols;

    if (symbols.empty()) {
        throw std::runtime_error("No symbols found for " + config.exchange +
                                 "/" + config.market_type);
    }

    ScopedEnvOverride start_guard("CREATE_BARS_START", config.start_date);
    BarAggregator& aggregator = BarAggregator::getInstance();

    std::size_t total_datasets = 0;
    for (const auto& policy : config.bar_policies) {
        AggregatorResetGuard reset_guard{aggregator};
        for (const auto& sym : symbols) {
            OhlcvBarMeta meta;
            meta.symbol = sym;
            meta.exchange_name = config.exchange;
            meta.market_type = config.market_type;
            meta.bar_close_policy = policy;

            auto dataset = std::make_shared<OhlcvDataset>(
                meta, std::chrono::system_clock::now(), false, true);
            dataset->mark_init_sync_done();
            aggregator.add_ohlcv_dataset(dataset);
            total_datasets++;
        }
        aggregator.run_full_tick_level_sync();
    }

    return total_datasets;
}

}  // namespace MarketData
