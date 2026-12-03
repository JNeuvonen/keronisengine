#include <iostream>

#include "market_data/offline_bar_generator.h"

int main(int argc, char* argv[]) {
    try {
        const auto config =
            MarketData::parse_offline_bar_generator_args(argc, argv);
        if (config.show_help) {
            std::cout << MarketData::offline_bar_generator_usage();
            return 0;
        }

        const std::size_t synced =
            MarketData::run_offline_bar_generator(config);
        std::cout << "Synced " << synced << " bar dataset(s) for "
                  << config.exchange << "/" << config.market_type << std::endl;
        return 0;
    } catch (const std::invalid_argument& e) {
        std::cerr << "Error: " << e.what() << "\n\n"
                  << MarketData::offline_bar_generator_usage();
        return 2;
    } catch (const std::exception& e) {
        std::cerr << "Fatal error: " << e.what() << std::endl;
        return 1;
    }
}
