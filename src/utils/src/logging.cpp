#include "logging.hpp"

#include <chrono>
#include <spdlog/sinks/dup_filter_sink.h>
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>

namespace dcn::utils
{
    std::shared_ptr<spdlog::logger> createLogger(
        const std::filesystem::path & file, const bool verbose,
        const std::size_t max_file_bytes, const std::size_t backups)
    {
        auto output = std::make_shared<spdlog::sinks::dup_filter_sink_mt>(std::chrono::seconds(5));
        output->add_sink(std::make_shared<spdlog::sinks::stdout_color_sink_mt>());
        output->add_sink(std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
            file.string(), max_file_bytes, backups));
        auto logger = std::make_shared<spdlog::logger>("server", output);
        logger->set_pattern("[%Y-%m-%d %H:%M:%S] [%l] %v");
        logger->set_level(verbose ? spdlog::level::debug : spdlog::level::info);
        // Info and below reach the file within the caller's flush interval; warnings at once.
        logger->flush_on(spdlog::level::warn);
        return logger;
    }
}
