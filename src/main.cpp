/** @file main.cpp
 * @brief Точка входа приложения и время жизни диагностики.
 */
#include "RuntimeApp.h"
#include "RuntimeConfig.h"
#include "ZigbeeRuntime.h"
#include "logging/Logging.h"

#include <iostream>
#include <stdexcept>

namespace logging = smart_home::logging;

int main(int argc, char *argv[]) {
    smart_home::runtime::RuntimeConfig config;
    logging::Config logging_config;
    std::vector<const char *> logging_arguments;
    try {
        config = smart_home::runtime::parseRuntimeConfig(argc, argv,
                                                         logging_arguments);
    } catch (const std::exception &error) {
        std::cerr << "Runtime configuration error: " << error.what() << '\n';
        return 2;
    }
    try {
        logging_config =
            logging::resolveConfig(static_cast<int>(logging_arguments.size()),
                                   logging_arguments.data(), std::cerr);
    } catch (const std::exception &error) {
        std::cerr << "Logging configuration error: " << error.what() << '\n';
        return 2;
    }
    try {
        logging::Session session(logging_config);
        logging::log(logging::Level::Info, "Main", "Application started.");
        try {
            const int result = smart_home::runtime::runRuntime(config);
            logging::log(logging::Level::Info, "Main", "Application finished.");
            return result;
        } catch (const smart_home::runtime::ZigbeeConfigurationError &error) {
            std::cerr << "Runtime configuration error: " << error.what()
                      << '\n';
            logging::log(logging::Level::Error, "Main",
                         "Invalid Zigbee inventory bindings.");
            return 2;
        } catch (const std::exception &error) {
            std::cerr << "Runtime failure: " << error.what() << '\n';
            logging::log(logging::Level::Critical, "Main",
                         "Unhandled application failure; exiting.");
            return 1;
        } catch (...) {
            logging::log(logging::Level::Critical, "Main",
                         "Unknown application failure; exiting.");
            return 1;
        }
    } catch (const std::exception &error) {
        std::cerr << "Cannot initialize logging configuration: " << error.what()
                  << '\n';
        return 2;
    } catch (...) {
        std::cerr << "Cannot initialize logging configuration.\n";
        return 2;
    }
}
