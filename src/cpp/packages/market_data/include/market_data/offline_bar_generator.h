#pragma once

#include <string>
#include <vector>

#include "market_data/bar_close_policy.h"

namespace MarketData {

struct OfflineBarGeneratorConfig {
    std::string exchange;
    std::string market_type;
    std::vector<BarClosePolicy> bar_policies;
    std::vector<std::string> symbols;
    std::string start_date;
    bool show_help = false;
};

// Parses a CLI bar policy spec:
//   time:<ms|100ms|1s|5s|1m|15m|1h|1d>
//   dollar:<amount>
//   tick:<count>
BarClosePolicy parse_bar_policy_spec(const std::string& spec);

OfflineBarGeneratorConfig parse_offline_bar_generator_args(int argc,
                                                           char* argv[]);

std::string offline_bar_generator_usage();

std::vector<std::string> discover_raw_trade_symbols(
    const std::string& data_dir_root, const std::string& exchange,
    const std::string& market_type);

// Runs BarAggregator::run_full_tick_level_sync() for each configured policy
// and symbol under DATA_DIR_ROOT. Returns the number of (symbol, policy)
// datasets synced.
std::size_t run_offline_bar_generator(const OfflineBarGeneratorConfig& config);

}  // namespace MarketData
