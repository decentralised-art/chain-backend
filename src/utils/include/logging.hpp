#pragma once

#include <filesystem>
#include <memory>
#include <spdlog/spdlog.h>

namespace dcn::utils
{
    std::shared_ptr<spdlog::logger> createLogger(
        const std::filesystem::path & file, bool verbose = false,
        std::size_t max_file_bytes = 10 * 1024 * 1024, std::size_t backups = 4);
}
