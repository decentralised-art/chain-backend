#pragma once

#include <filesystem>

namespace dcn::utils
{
    // Owns only a newly created child directory; its contents are disposable.
    class TemporaryDirectory
    {
    public:
        explicit TemporaryDirectory(const std::filesystem::path & parent);
        ~TemporaryDirectory();
        TemporaryDirectory(const TemporaryDirectory &) = delete;
        TemporaryDirectory & operator=(const TemporaryDirectory &) = delete;
        const std::filesystem::path & path() const { return _path; }
    private:
        std::filesystem::path _path;
    };
}
