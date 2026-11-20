#pragma once

#include <filesystem>
#include <string_view>

namespace dcn::utils
{
    // Owns only a newly created child directory; its contents are disposable.
    class TemporaryDirectory
    {
    public:
        // Creates `<parent>/<prefix><random>`. In a directory other users share, such as the
        // system temp directory, give it a prefix rather than a fixed subdirectory of its own:
        // whoever creates a fixed name first owns it, and with it every directory made inside.
        explicit TemporaryDirectory(const std::filesystem::path & parent, std::string_view prefix = {});
        ~TemporaryDirectory();
        TemporaryDirectory(const TemporaryDirectory &) = delete;
        TemporaryDirectory & operator=(const TemporaryDirectory &) = delete;
        const std::filesystem::path & path() const { return _path; }
    private:
        std::filesystem::path _path;
    };
}
