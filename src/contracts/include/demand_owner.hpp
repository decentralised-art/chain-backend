#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

namespace dcn::contracts
{
// Static credentials use the immutable grant index. Services credentials use
// their logical project and key. Each dispatch also pins the issued version.
struct DemandOwner
{
    size_t grant = 0;
    std::string project, key;
    int64_t version = 0;

    DemandOwner(size_t index = 0) : grant(index) {}
    DemandOwner(std::string projectId, std::string keyId, int64_t issued)
        : project(std::move(projectId)), key(std::move(keyId)), version(issued)
    {
    }
    bool managed() const { return !project.empty(); }
    bool operator==(const DemandOwner&) const = default;
    std::string client() const { return "team." + project; }
    static bool validId(const std::string& value)
    {
        return value.size() == 32 && value.find_first_not_of("0123456789abcdef") == std::string::npos;
    }
};
} // namespace dcn::contracts
