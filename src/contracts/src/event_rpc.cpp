#include "event_rpc.hpp"

#include "event_index.hpp"
#include "http_transport.hpp"

#include <algorithm>
#include <charconv>
#include <optional>
#include <tuple>

namespace dcn::contracts
{
std::vector<Provider> eventSpares(const std::string& primary, const std::string& reference, const J& urls,
                                  std::shared_ptr<RpcBudget> budget)
{
    check(urls.is_array() && urls.size() <= 4, "Expected at most four standby event RPCs");
    if (urls.empty()) return {};
    std::set<std::tuple<std::string, unsigned, std::string>> endpoints;
    auto reserve = [&](const std::string& url)
    {
        auto ep = rpc::parseEndpoint(url);
        check(ep && !ep->tls && (ep->host == "127.0.0.1" || ep->host == "::1") &&
                  url.find_first_of("?#@\r\n") == url.npos,
              "Event RPC must be local HTTP");
        unsigned port {};
        const auto end = ep->port.data() + ep->port.size();
        const auto [p, ec] = std::from_chars(ep->port.data(), end, port);
        check(ec == std::errc {} && p == end && port && port <= 65535, "Invalid event RPC port");
        while (!ep->target.empty() && ep->target.back() == '/') ep->target.pop_back();
        check(endpoints.emplace(ep->host, port, ep->target).second, "Distinct event RPCs required");
    };
    reserve(primary);
    if (!reference.empty()) reserve(reference);
    for (const auto& value : urls)
    {
        check(value.is_string(), "Expected an event RPC URL");
        reserve(value.get_ref<const std::string&>());
    }
    std::vector<Provider> out;
    for (const auto& url : urls) out.push_back(makeProvider(url.get_ref<const std::string&>(), budget));
    return out;
}

EventRpcPool::EventRpcPool(const Context& base, const std::vector<Provider>& spares, std::chrono::milliseconds delay)
    : cooldown(delay), nodes{base.rpc, base.reference}, controlSlot(base.reference ? 1 : 0)
{
    for (const auto& provider : spares) nodes.push_back(provider.call);
    retryAfter.resize(nodes.size());
}

J EventRpcPool::snapshot() const
{
    return {{"primary_slot", dataSlot}, {"reference_slot", controlSlot ? J(controlSlot) : J(nullptr)},
            {"standbys", nodes.size() - 2}, {"failures", failures}, {"switches", switches},
            {"head_retries", resamples}};
}

J EventRpcPool::run(Context& base, const std::function<J(Context&)>& action)
{
    if (nodes.size() == 2) return action(base);
    // Slots 0 and 1 retain their dedicated roles. A spare can replace either,
    // but cannot validate its own data. Prefer the configured pair after cooldown.
    const auto now = Clock::now();
    std::vector<bool> excluded;
    for (auto until : retryAfter) excluded.push_back(until > now);
    auto choose = [&](size_t preferred, size_t other)
    {
        if (!excluded[preferred]) return preferred;
        for (size_t i = 2; i < nodes.size(); ++i)
            if (i != other && !excluded[i]) return i;
        return nodes.size();
    };
    std::vector<size_t> propagating;
    bool resampled = false;
    for (;;)
    {
        const auto data = choose(0, 1);
        const auto control = base.reference ? choose(1, data) : size_t{0};
        if (data == nodes.size() || control == nodes.size())
        {
            // A just-announced block can be temporarily missing on another replica.
            // If no pair succeeded, revisit these heads at the next poll. Leave
            // transport, quota and historical-data cooldowns in place.
            for (auto slot : propagating) retryAfter[slot] = Clock::time_point{};
            fail(503, "No independent event RPC pair available", "event_rpc_unavailable");
        }

        size_t failed = nodes.size();
        std::optional<uint64_t> primaryHeight, controlHeight;
        // The chain verifier can wrap transport errors. Record the actual failing
        // endpoint at the RPC boundary, without treating validation failures as outages.
        auto observe = [&](size_t i) -> Rpc
        {
            return [&, i](const std::string& method, const J& params)
            {
                failed = nodes.size();
                try
                {
                    auto result = nodes[i](method, params);
                    auto& height = i == data ? primaryHeight : controlHeight;
                    if (result.is_null() && (method == "eth_getLogs" ||
                        (method == "eth_getBlockByNumber" && params[0] != "finalized")))
                    {
                        if (method == "eth_getBlockByNumber" && height && params[0] == quantity(*height))
                            propagating.push_back(i);
                        fail(502, "Requested event history is not available", "node_unavailable");
                    }
                    if (!height && method == "eth_getBlockByNumber" && params[0] == "latest" && result.is_object())
                        height = number(result.at("number"));
                    return result;
                }
                catch (const Error& e)
                {
                    const auto message = lower(e.what());
                    const bool missingHistory = e.code == "rpc_rejected" &&
                        (method == "eth_getLogs" || method == "eth_getBlockByNumber") &&
                        (message.contains("pruned") || message.contains("historical state unavailable") ||
                         message.contains("history is not available") || message.contains("missing trie node") ||
                         message.contains("header not found"));
                    if (missingHistory || e.retryProvider || e.code == "node_unavailable" || e.code == "rpc_timeout" ||
                        e.code == "too_large" ||
                        (e.code == "rpc_rejected" && (e.rpcCode == -32099 || e.rpcCode == -32603 ||
                                                      e.rpcCode == -32005 || e.rpcCode == 429 || e.rpcCode == -32701)))
                        failed = i;
                    throw;
                }
            };
        };
        Context attempt = base;
        attempt.rpc = observe(data);
        if (control) attempt.reference = observe(control);
        try
        {
            auto result = action(attempt);
            if (data != dataSlot || control != controlSlot) ++switches;
            dataSlot = data;
            controlSlot = control;
            return result;
        }
        catch (const Error& e)
        {
            // Different heights can occur while a new block propagates. Verify
            // both nodes again once. Never vote away a conflicting block hash.
            if (e.code == "provider_disagreement" && primaryHeight && controlHeight &&
                !compatibleHeadHeights(attempt, *primaryHeight, *controlHeight))
            {
                if (!resampled)
                {
                    resampled = true;
                    ++resamples;
                    continue;
                }
                const auto floor = std::min(*primaryHeight, *controlHeight);
                if (header(attempt.rpc, floor).at("hash") != header(attempt.reference, floor).at("hash"))
                    throw;
                failed = *primaryHeight < *controlHeight ? data : control;
                if (std::max(*primaryHeight, *controlHeight) - floor == 1) propagating.push_back(failed);
            }
            if (e.code == "provider_behind") failed = data;
            if (failed == nodes.size()) throw;
            ++failures;
            excluded[failed] = true;
            retryAfter[failed] = Clock::now() + cooldown;
        }
    }
}

J EventRpcPool::sync(Context& base, int64_t maxBlocks, int64_t keepBlocks)
{
    return run(base, [&](Context& attempt) { return syncEventIndex(attempt, maxBlocks, keepBlocks); });
}

int64_t EventRpcPool::recent(Context& base)
{
    return run(base, [&](Context& attempt)
    {
        if (nodes.size() > 2) verifyChain(attempt);
        return header(attempt.rpc, "latest");
    }).at("number").get<int64_t>();
}
} // namespace dcn::contracts
