#include "temporary_directory.hpp"

#include <cstdint>
#include <format>
#include <random>
#include <stdexcept>

namespace dcn::utils
{
    TemporaryDirectory::TemporaryDirectory(const std::filesystem::path & parent, const std::string_view prefix)
    {
        const auto root = std::filesystem::absolute(parent);
        std::filesystem::create_directories(root);
        std::random_device random;
        for(int attempt = 0; attempt < 16; ++attempt)
        {
            // Short, because tools write nested outputs under it and Windows paths stop at 260 characters.
            const auto candidate = root / std::format("{}{:08x}", prefix, static_cast<std::uint32_t>(random()));
            if(std::filesystem::create_directory(candidate))
            {
                _path = candidate;
                return;
            }
        }
        throw std::runtime_error("Cannot create a unique temporary directory");
    }

    TemporaryDirectory::~TemporaryDirectory()
    {
        std::error_code error;
        std::filesystem::remove_all(_path, error);
    }
}
