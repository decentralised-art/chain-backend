#include "contracts_rpc.hpp"

#include "http_transport.hpp"
#include "tx_internal.hpp"

#include <algorithm>
#include <charconv>
#include <deque>
#include <future>
#include <mutex>
#include <thread>

namespace dcn::contracts
{
namespace
{
using Clock = std::chrono::steady_clock;
int responseLimitMiB(const std::string& method, const J& params)
{
    if (method == "debug_traceTransaction") return traceBudgetMiB;
    // Receipt batches include all emitted logs. Full blocks include every transaction's input.
    if (method == "trace_block" || method == "trace_filter" || method == "eth_getBlockReceipts" ||
        method == "eth_getLogs" || method == "debug_traceCall" ||
        (method == "eth_getBlockByNumber" && params.is_array() && params.size() == 2 && params[1] == true))
        return 32;
    return 4;
}

struct Count
{
    uint64_t calls = 0, errors = 0, ms = 0, maxMs = 0, joined = 0, bytes = 0;
    int64_t lastSuccess = 0, lastFailure = 0;
    std::string lastError;
};
class Network
{
    // A caller whose local authorization failed cannot decide another job's
    // outcome. Only an actual provider attempt may be shared with waiters.
    struct NotDispatched {};
    asio::io_context io;
    asio::executor_work_guard<asio::io_context::executor_type> guard = asio::make_work_guard(io);
    std::map<int, std::shared_ptr<rpc::JsonRpcClient>> clients;
    std::thread runner;
    std::mutex lock;
    Clock::time_point resumeAt {};
    std::map<std::string, std::shared_future<J>> pending;
    std::map<std::string, Count> counters;
    std::map<std::string, J> codes;
    std::deque<std::string> age;
    uint64_t hits = 0;
    std::shared_ptr<RpcBudget> budget;
    const bool reference;

public:
    Network(const std::string& url, std::shared_ptr<RpcBudget> allowance, bool control)
        : budget(std::move(allowance)), reference(control)
    {
        auto ep = rpc::parseEndpoint(url);
        check(ep && !ep->tls && (ep->host == "127.0.0.1" || ep->host == "::1") &&
                  url.find_first_of("?#@\r\n") == url.npos,
              "RPC must be local HTTP");
        for (int mib : {4, 8, 32, 64})
        {
            rpc::HttpTransportConfig cfg;
            cfg.request_timeout = std::chrono::seconds(mib > 32 ? 45 : 15);
            cfg.max_response_bytes = static_cast<size_t>(mib) << 20;
            // Metered calls must not replay a POST internally on a stale pooled socket.
            if (budget) cfg.max_idle_connections = 0;
            auto transport = rpc::makeHttpTransport(io, url, cfg);
            check(bool(transport), "Invalid RPC endpoint");
            rpc::JsonRpcConfig policy {.max_attempts = 1};
            policy.on_response = [this](std::string_view method, size_t n)
            {
                std::lock_guard g(lock);
                counters[std::string(method)].bytes += n;
            };
            clients.emplace(mib, std::make_shared<rpc::JsonRpcClient>(transport, policy));
        }
        runner = std::thread([this] { io.run(); });
    }
    ~Network()
    {
        guard.reset();
        io.stop();
        if (runner.joinable()) runner.join();
    }
    J snapshot()
    {
        std::lock_guard g(lock);
        J out = J::object();
        for (auto& [key, v] : counters)
            out[key] = {{"calls", v.calls},
                        {"errors", v.errors},
                        {"ms", v.ms},
                        {"max_ms", v.maxMs},
                        {"coalesced", v.joined},
                        {"bytes", v.bytes},
                        {"last_success_ms", v.lastSuccess ? J(v.lastSuccess) : J(nullptr)},
                        {"last_failure_ms", v.lastFailure ? J(v.lastFailure) : J(nullptr)},
                        {"last_error", v.lastError.empty() ? J(nullptr) : J(v.lastError)}};
        if (hits) out["eth_getCode"]["cache_hits"] = hits;
        return out;
    }
    // A code read is reusable only for the same provider, account and exact block hash.
    // The following call still checks canonicality and is never served from storage.
    J code(const std::string& to, const J& block)
    {
        const auto key = to + block.at("hash").get<std::string>();
        {
            std::lock_guard g(lock);
            if (auto it = codes.find(key); it != codes.end())
            {
                ++hits;
                return it->second;
            }
        }
        auto result = pinned([this](auto& m, auto& p) { return invoke(m, p); }, "eth_getCode", {to}, block);
        if (result.is_string())
        {
            const auto& text = result.get_ref<const std::string&>();
            if (text.size() > 2 && text.size() <= 65538 && text.starts_with("0x") && text.size() % 2 == 0 &&
                text.find_first_not_of("abcdefABCDEF0123456789", 2) == text.npos)
            {
                std::lock_guard g(lock);
                if (codes.emplace(key, result).second) age.push_back(key);
                if (age.size() > 128)
                {
                    codes.erase(age.front());
                    age.pop_front();
                }
            }
        }
        return result;
    }
    J invoke(const std::string& method, const J& params)
    {
        for (;;)
        {
            RpcBudget::checkpoint();
            try
            {
                auto result = invokeOnce(method, params);
                // The shared future must already reflect the provider's result.
                // Cancellation here affects only the job that initiated the call.
                RpcBudget::checkpoint();
                return result;
            }
            catch (const NotDispatched&)
            {
                // Re-elect an owner under the lock and check its own limits.
            }
        }
    }

private:
    J invokeOnce(const std::string& method, const J& params)
    {
        // Share only overlapping reads. An explicit recheck after a completed
        // read must always reach the provider, even within the same request.
        const bool shared = method == "trace_block" || method == "trace_filter" || method == "eth_chainId" ||
                            method == "eth_blockNumber" ||
                            (method == "eth_getBlockByNumber" && params.size() == 2 && params[1] == false) ||
                            method == "eth_getTransactionReceipt" || method == "eth_getCode" ||
                            (method == "eth_call" && params.size() == 2 && params[1].is_object() &&
                             params[1].contains("blockHash") && params[1].value("requireCanonical", false));
        const std::string key = shared ? method + params.dump() : "";
        std::promise<J> producer;
        std::shared_future<J> wait;
        {
            std::lock_guard g(lock);
            // Avoid charging a new call the loopback bridge would reject locally.
            // Never undo a charge for an already dispatched (possibly billable) request.
            const auto now = Clock::now();
            if (resumeAt > now)
            {
                Error limited(429, "Provider is rate limited", "rpc_rate_limited", 429);
                limited.retryAfterSeconds =
                    static_cast<int>(std::chrono::ceil<std::chrono::seconds>(resumeAt - now).count());
                throw limited;
            }
            if (shared)
            {
                auto it = pending.find(key);
                if (it == pending.end())
                    pending.emplace(key, producer.get_future().share());
                else
                {
                    wait = it->second;
                    ++counters[method].joined;
                }
            }
        }
        if (wait.valid())
        {
            while (wait.wait_for(std::chrono::milliseconds(100)) == std::future_status::timeout)
                RpcBudget::checkpoint();
            RpcBudget::checkpoint();
            return wait.get();
        }
        const auto start = Clock::now();
        bool dispatched = false;
        auto finish = [&](const std::string& error)
        {
            std::lock_guard g(lock);
            pending.erase(key);
            if (!dispatched) return;
            auto& count = counters[method];
            ++count.calls;
            const auto stamp = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::system_clock::now().time_since_epoch()).count();
            if (error.empty()) count.lastSuccess = stamp;
            else
            {
                ++count.errors;
                count.lastFailure = stamp;
                count.lastError = error;
            }
            const uint64_t ms = std::chrono::ceil<std::chrono::milliseconds>(Clock::now() - start).count();
            count.ms += ms;
            count.maxMs = std::max(count.maxMs, ms);
        };
        try
        {
            auto client = clients.at(responseLimitMiB(method, params));
            // Only the owner of the in-flight request reserves units. Failures after
            // this point can still be billable, so the charge is not refunded.
            if (budget) budget->charge(method, reference);
            dispatched = true;
            auto response = asio::co_spawn(io,
                                           client->call(method, params.is_null() ? J::array() : params, false),
                                           asio::use_future)
                                .get();
            if (!response)
            {
                auto& e = response.error();
                using Kind = rpc::RpcError::Kind;
                if (e.kind == Kind::QUOTA || e.code == 402)
                    throw Error(429, "Provider quota exhausted", "rpc_quota_exceeded", e.code);
                if (e.code == 401 || e.code == 403)
                    throw Error(503, "Access to provider denied", "rpc_access_denied", e.code);
                if (e.code == -32077 || e.code == 429 || (e.kind == Kind::THROTTLED && e.code != -32005))
                {
                    int seconds = 0;
                    const auto end = e.data.data() + e.data.size();
                    const auto parsed = std::from_chars(e.data.data(), end, seconds);
                    if (parsed.ec != std::errc{} || parsed.ptr != end || seconds < 1 || seconds > 86400)
                        seconds = 60;
                    Error limited(429, "Provider is rate limited", "rpc_rate_limited", e.code);
                    std::lock_guard g(lock);
                    const auto now = Clock::now();
                    resumeAt = std::max(resumeAt, now + std::chrono::seconds(seconds));
                    limited.retryAfterSeconds =
                        static_cast<int>(std::chrono::ceil<std::chrono::seconds>(resumeAt - now).count());
                    throw limited;
                }
                if (e.kind == Kind::TIMEOUT || e.code == -32098)
                    throw Error(504, "Provider timed out", "rpc_timeout", e.code);
                if (e.code == -32099)
                    throw Error(503, "Provider unavailable", "node_unavailable", e.code);
                if (e.code == -32601 || e.code == -32004)
                    throw Error(503, "Method unavailable", "rpc_method_unavailable", e.code);
                if (e.code == 400 || e.code == -32600 || e.code == -32602 || e.code == -32700)
                    throw Error(422, "Provider rejected request parameters", "rpc_invalid_request", e.code);
                if (e.code == -32097)
                    throw Error(502, "Provider response exceeds local limit", "too_large", e.code);
                if (e.code)
                {
                    Error rejected(422, method + ": " + e.message.substr(0, 512), "rpc_rejected", e.code);
                    rejected.retryProvider =
                        e.retryable() || e.kind == rpc::RpcError::Kind::QUOTA || e.kind == rpc::RpcError::Kind::LIMIT;
                    throw rejected;
                }
                if (e.kind == rpc::RpcError::Kind::PROTOCOL) fail(502, "Invalid RPC response", "rpc_protocol");
                if (e.kind == rpc::RpcError::Kind::LIMIT) fail(502, "Response exceeds limit", "too_large");
                fail(502, "RPC failed or timed out: " + method, "node_unavailable");
            }
            finish({});
            if (shared) producer.set_value(*response);
            return std::move(*response);
        }
        catch (const Error& e)
        {
            finish(e.code);
            if (shared)
                producer.set_exception(dispatched ? std::current_exception() : std::make_exception_ptr(NotDispatched{}));
            throw;
        }
        catch (...)
        {
            finish("transport_error");
            if (shared)
                producer.set_exception(dispatched ? std::current_exception() : std::make_exception_ptr(NotDispatched{}));
            throw;
        }
    }
};
} // namespace
Provider makeProvider(const std::string& url, std::shared_ptr<RpcBudget> budget, bool reference)
{
    auto state = std::make_shared<Network>(url, std::move(budget), reference);
    return {[state](const std::string& m, const J& p) { return state->invoke(m, p); },
            [state](const std::string& to, const J& b) { return state->code(to, b); },
            [state] { return state->snapshot(); }};
}
void verifyChain(Context& c) { tx::verifyChain(c); }
} // namespace dcn::contracts
