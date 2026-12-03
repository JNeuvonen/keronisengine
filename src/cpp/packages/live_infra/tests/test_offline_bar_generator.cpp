#include <catch2/catch_all.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "market_data/offline_bar_generator.h"

namespace fs = std::filesystem;

namespace {

struct ScopedTempDir {
    fs::path path;
    explicit ScopedTempDir(const std::string& tag) {
        const auto ns =
            std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() /
               ("keronis_" + tag + "_" + std::to_string(ns));
        fs::create_directories(path);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

MarketData::OfflineBarGeneratorConfig parse_args(
    std::vector<std::string> args) {
    std::vector<char*> argv;
    argv.reserve(args.size());
    for (auto& a : args) argv.push_back(a.data());
    return MarketData::parse_offline_bar_generator_args(
        static_cast<int>(argv.size()), argv.data());
}

}  // namespace

TEST_CASE("parse_bar_policy_spec parses time, dollar, and tick policies",
          "[offline_bar_generator]") {
    const auto p_ms = MarketData::parse_bar_policy_spec("time:100ms");
    REQUIRE(p_ms.is_time_bar);
    REQUIRE_FALSE(p_ms.is_exchange_bar);
    REQUIRE(p_ms.time_ms == 100);

    const auto p_raw = MarketData::parse_bar_policy_spec("time:2500");
    REQUIRE(p_raw.is_time_bar);
    REQUIRE(p_raw.time_ms == 2500);

    const auto p_s = MarketData::parse_bar_policy_spec("time:5s");
    REQUIRE(p_s.time_ms == 5000);

    const auto p_m = MarketData::parse_bar_policy_spec("time:15m");
    REQUIRE(p_m.time_ms == 15LL * 60 * 1000);

    const auto p_h = MarketData::parse_bar_policy_spec("time:1h");
    REQUIRE(p_h.time_ms == 60LL * 60 * 1000);

    const auto p_d = MarketData::parse_bar_policy_spec("time:1d");
    REQUIRE(p_d.time_ms == 24LL * 60 * 60 * 1000);

    const auto p_dollar = MarketData::parse_bar_policy_spec("dollar:100000.5");
    REQUIRE(p_dollar.is_dollar_bar);
    REQUIRE(p_dollar.dollar_amount == Catch::Approx(100000.5));

    const auto p_tick = MarketData::parse_bar_policy_spec("tick:500");
    REQUIRE(p_tick.is_tick_count_bar);
    REQUIRE(p_tick.tick_count == 500);
}

TEST_CASE("parse_bar_policy_spec rejects malformed specs",
          "[offline_bar_generator]") {
    REQUIRE_THROWS_AS(MarketData::parse_bar_policy_spec(""),
                      std::invalid_argument);
    REQUIRE_THROWS_AS(MarketData::parse_bar_policy_spec("time"),
                      std::invalid_argument);
    REQUIRE_THROWS_AS(MarketData::parse_bar_policy_spec("time:"),
                      std::invalid_argument);
    REQUIRE_THROWS_AS(MarketData::parse_bar_policy_spec("time:0s"),
                      std::invalid_argument);
    REQUIRE_THROWS_AS(MarketData::parse_bar_policy_spec("time:-5s"),
                      std::invalid_argument);
    REQUIRE_THROWS_AS(MarketData::parse_bar_policy_spec("time:5w"),
                      std::invalid_argument);
    REQUIRE_THROWS_AS(MarketData::parse_bar_policy_spec("dollar:0"),
                      std::invalid_argument);
    REQUIRE_THROWS_AS(MarketData::parse_bar_policy_spec("dollar:-10"),
                      std::invalid_argument);
    REQUIRE_THROWS_AS(MarketData::parse_bar_policy_spec("tick:0"),
                      std::invalid_argument);
    REQUIRE_THROWS_AS(MarketData::parse_bar_policy_spec("tick:1.5"),
                      std::invalid_argument);
    REQUIRE_THROWS_AS(MarketData::parse_bar_policy_spec("volume:100"),
                      std::invalid_argument);
}

TEST_CASE("parse_offline_bar_generator_args parses flags and validates inputs",
          "[offline_bar_generator]") {
    const auto cfg = parse_args({"create_bars", "--exchange", "binance",
                                 "--market", "swap", "--bar", "time:1s",
                                 "--bar", "dollar:50000", "--symbols",
                                 "BTCUSDT, ETHUSDT", "--start", "2026-01-15"});
    REQUIRE_FALSE(cfg.show_help);
    REQUIRE(cfg.exchange == "binance");
    REQUIRE(cfg.market_type == "swap");
    REQUIRE(cfg.bar_policies.size() == 2);
    REQUIRE(cfg.bar_policies[0].is_time_bar);
    REQUIRE(cfg.bar_policies[0].time_ms == 1000);
    REQUIRE(cfg.bar_policies[1].is_dollar_bar);
    REQUIRE(cfg.bar_policies[1].dollar_amount == Catch::Approx(50000.0));
    REQUIRE(cfg.symbols == std::vector<std::string>{"BTCUSDT", "ETHUSDT"});
    REQUIRE(cfg.start_date == "2026-01-15");

    const auto help_cfg = parse_args({"create_bars", "--help"});
    REQUIRE(help_cfg.show_help);

    REQUIRE_THROWS_AS(
        parse_args({"create_bars", "--exchange", "binance", "--market", "swap"}),
        std::invalid_argument);
    REQUIRE_THROWS_AS(
        parse_args({"create_bars", "--exchange", "binance", "--bar", "time:1s"}),
        std::invalid_argument);
    REQUIRE_THROWS_AS(
        parse_args({"create_bars", "--exchange", "binance", "--market", "swap",
                    "--bar", "time:1s", "--start", "2026/01/15"}),
        std::invalid_argument);
    REQUIRE_THROWS_AS(
        parse_args({"create_bars", "--exchange", "binance", "--market", "swap",
                    "--bar", "time:1s", "--unknown"}),
        std::invalid_argument);
}

TEST_CASE("discover_raw_trade_symbols lists sorted symbol dirs and skips hidden",
          "[offline_bar_generator]") {
    ScopedTempDir tmp("discover_bars");
    const fs::path base = tmp.path / "raw" / "trades" / "polygon" / "stock";
    fs::create_directories(base / "NVDA");
    fs::create_directories(base / "AAPL");
    fs::create_directories(base / ".hidden");
    {
        std::ofstream f(base / "README.txt");
        f << "ignore regular files";
    }

    const auto syms = MarketData::discover_raw_trade_symbols(
        tmp.path.string(), "polygon", "stock");
    REQUIRE(syms == std::vector<std::string>{"AAPL", "NVDA"});

    REQUIRE_THROWS_AS(MarketData::discover_raw_trade_symbols(
                          tmp.path.string(), "nonexistent", "spot"),
                      std::runtime_error);
}
