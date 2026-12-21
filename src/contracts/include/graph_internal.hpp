#pragma once

#include "graph.hpp"

namespace dcn::contracts::graph_detail
{
inline constexpr int64_t maxPosition = 9007199254740991LL;
inline constexpr auto zeroAddress = "0x0000000000000000000000000000000000000000";

inline bool position(const J& n) { return n.is_number_integer() && n >= 0 && n <= maxPosition; }
inline bool hashValid(const J& hash)
{
    if (!hash.is_string()) return false;
    const auto& s = hash.get_ref<const std::string&>();
    return s.size() == 66 && s.starts_with("0x") &&
           s.find_first_not_of("0123456789abcdefABCDEF", 2) == std::string::npos;
}
inline void requireRule(bool valid, const std::string& message)
{
    if (!valid) fail(400, message, "invalid_dependency");
}
inline J field(const J& obj, const std::string& key) { return obj.contains(key) ? obj.at(key) : J(nullptr); }

int64_t queryNumber(const J& q, const std::string& key, int64_t fallback);
bool queryFlag(const J& q, const std::string& key);
J readAnchor(Context& c);
std::string blockHash(Context& c, int64_t height);
std::string addressWord(const J& raw);
std::string eventSpec(const J& fragment);
J parseEvent(const std::string& event);
void record(Context& c,
            const J& watch,
            const J& target,
            const std::string& evidence,
            int64_t height,
            const J& hash,
            const J& txHash,
            int64_t sequence);
J snapshot(Context& c, const std::string& owner, const J& query);
J searchCatalogue(Context& c, const J& query);
J discover(Context& c, const J& body);
} // namespace dcn::contracts::graph_detail
