#include "unified.hpp"

#include "compiler.hpp"
#include "contracts.hpp"
#include "crypto.hpp"
#include "event_admission.hpp"
#include "event_service.hpp"
#include "demand.hpp"
#include "graph.hpp"
#include "history.hpp"
#include "live_calls.hpp"
#include "tx.hpp"
#include "tx_internal.hpp"

#include <charconv>
#include <condition_variable>
#include <thread>

namespace dcn::contracts
{
namespace
{
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using http::Header;
struct Input
{
    std::string method, path, query, raw, op;
    int cost = 0;
};
std::string decode(const std::string& str)
{
    std::string out;
    for (size_t i = 0; i < str.size(); ++i)
    {
        if (str[i] == '%')
        {
            check(i + 2 < str.size(), "Truncated URL escape");
            unsigned char x {};
            auto [p, ec] = std::from_chars(str.data() + i + 1, str.data() + i + 3, x, 16);
            check(ec == std::errc {} && p == str.data() + i + 3 && x > 0, "Invalid URL escape");
            out += static_cast<char>(x);
            i += 2;
        }
        else
            out += str[i] == '+' ? ' ' : str[i];
    }
    return out;
}
J parameters(const Input& req)
{
    if (req.method == "POST")
    {
        check(req.query.empty(), "Unexpected query parameters");
        bool valid = true;
        auto obj = J::parse(
            req.raw,
            [&](int depth, J::parse_event_t, J&)
            {
                if (depth > 128) valid = false;
                return valid;
            },
            false);
        if (!valid || obj.is_discarded()) fail(400, "Malformed JSON", "bad_json");
        check(obj.is_object(), "Expected an object");
        return obj;
    }
    J params = J::object();
    std::istringstream query(req.query);
    for (std::string pair; std::getline(query, pair, '&');)
    {
        auto sep = pair.find('=');
        const auto key = decode(pair.substr(0, sep));
        check(!key.empty() && !params.contains(key), "Invalid or duplicate query parameter");
        params[key] = sep == pair.npos ? "" : decode(pair.substr(sep + 1));
    }
    return params;
}
http::Response reply(int code, const J& value)
{
    http::Response res;
    res.setCode(static_cast<http::Code>(code))
        .setVersion("HTTP/1.1")
        .setHeader(Header::RequestId, base64url(crypto::randomBytes(16)))
        .setHeader(Header::Connection, "close")
        .setHeader(Header::ContentType, "application/json; charset=utf-8")
        .setHeader(Header::CacheControl, "no-store")
        .setHeader(Header::NoSniff, "nosniff")
        .setBodyWithContentLength(value.dump(-1, ' ', false, J::error_handler_t::replace));
    return res;
}
http::Response problem(const Error& e) { return reply(e.status, {{"message", e.what()}, {"code", e.code}}); }
class Service
{
    Settings settings;
    Stats stats;
    int remaining, units, operators = 60;
    Clock::time_point window = Clock::now();
    EventAdmission admission;
    std::mutex budget, writes, indexing, compileLock, demandWriter;
    Connection initial;
    std::vector<std::unique_ptr<Connection>> connections;
    std::mutex freeLock;
    std::vector<Context*> available;
    asio::thread_pool workers {6};
    std::condition_variable_any wake;
    std::jthread scanner;
    std::unique_ptr<EventService> events;
    Input authorize(const http::Request& req, EventAdmission::Ticket& ticket)
    {
        auto single = [&](Header h)
        {
            const auto v = req.getHeader(h);
            check(v.size() <= 1, "Ambiguous request header");
            return v.empty() ? std::string() : v.front();
        };
        const auto key = single(Header::ContractsKey);
        const J* scopes = nullptr;
        for (auto& grant : settings.grants)
            if (crypto::equalConstantTime(key, grant.at("key").get_ref<const std::string&>()))
                scopes = &grant.at("scopes");
        if (!scopes) fail(401, "Contracts API key required", "unauthorized");
        const auto project = single(Header::Project);
        if (!project.empty() && project != settings.base.project) fail(403, "Wrong project", "project_mismatch");
        if (!req.getHeader(Header::TransferEncoding).empty()) fail(400, "Use Content-Length");
        const auto path = req.getPath().getFullPath().substr(10);
        if (path.empty() || !path.starts_with('/')) fail(404, "Unknown route", "not_found");
        const auto op = path.substr(1, path.find('/', 1) - 1);
        const bool post = req.getMethod() == http::Method::POST;
        if (!post && req.getMethod() != http::Method::GET) fail(405, "Unsupported method", "bad_method");
        static const std::set<std::string> posts = {"demand",
                                                    "watch-refresh",
                                                    "compile",
                                                    "watch",
                                                    "status",
                                                    "prepare",
                                                    "send",
                                                    "confirm",
                                                    "call",
                                                    "follow",
                                                    "simulate",
                                                    "discover",
                                                    "event-index",
                                                    "live-calls",
                                                    "index"};
        static const std::set<std::string> gets = {"demand",
                                                   "health",
                                                   "ready",
                                                   "metrics",
                                                   "watch",
                                                   "index",
                                                   "events",
                                                   "event-index",
                                                   "event-changes",
                                                   "execution",
                                                   "live-calls",
                                                   "creations",
                                                   "observations",
                                                   "deployments",
                                                   "dependencies"};
        if (post ? (!posts.contains(op) || path != "/" + op) : !gets.contains(op))
            fail(404, "Unknown route", "not_found");
        if (!post && path != "/" + op && op != "deployments" && op != "observations" && op != "dependencies")
            fail(404, "Unknown route", "not_found");
        const auto has = [&](const std::string& permission)
        { return std::find(scopes->begin(), scopes->end(), permission) != scopes->end(); };
        const bool monitor = !post && (op == "metrics" || op == "ready") && has("admin");
        static const std::map<std::string, std::string> names = {{"demand", "follow"},
                                                                 {"watch-refresh", "follow"},
                                                                 {"live-calls", "admin"},
                                                                 {"index", "admin"},
                                                                 {"event-index", "admin"},
                                                                 {"watch", "follow"},
                                                                 {"status", "confirm"},
                                                                 {"call", "read"},
                                                                 {"discover", "read"}};
        const std::string scope = monitor              ? "admin"
                                  : !post              ? (op == "metrics" ? "admin" : "read")
                                  : names.contains(op) ? names.at(op)
                                                       : op;
        if (!has(scope) && !(post && (op == "demand" || op == "watch-refresh") && has("admin")))
            fail(403, "Missing project scope", "forbidden");
        static const std::map<std::string, int> costs = {{"demand", 5},
                                                         {"watch-refresh", 5},
                                                         {"compile", 20},
                                                         {"live-calls", 10},
                                                         {"index", 10},
                                                         {"event-index", 10},
                                                         {"simulate", 4},
                                                         {"discover", 3},
                                                         {"follow", 5},
                                                         {"watch", 3}};
        const int cost = monitor ? 0 : post && costs.contains(op) ? costs.at(op) : 1;
        const bool feed = settings.eventsEnabled && EventAdmission::isFeed(post, path);
        if (feed) check(req.getBody().empty(), "Event feed GET requests cannot contain a body");
        {
            // HTTP handlers may run on different IO threads. Reserve capacity and
            // debit the shared window together, without holding a lock across IO.
            std::lock_guard lock(budget);
            const auto now = Clock::now();
            if (now - window >= 60s)
            {
                remaining = settings.rpm;
                units = settings.units;
                operators = 60;
                window = now;
            }
            if (monitor)
            {
                if (operators <= 0 || !(ticket = admission.tryAcquire(false, true)))
                    fail(429, "Monitoring budget exceeded", "busy");
                --operators;
            }
            else
            {
                if (remaining <= 0 || units < cost || !(ticket = admission.tryAcquire(feed)))
                    fail(429, "Project request budget exceeded", "busy");
                units -= cost;
                --remaining;
            }
        }
        if (post)
        {
            const auto type = lower(single(Header::ContentType));
            const auto length = single(Header::ContentLength);
            check(!length.empty() && length.find_first_not_of("0123456789") == length.npos, "Invalid Content-Length");
            if (type != "application/json" && !type.starts_with("application/json;"))
                fail(415, "Expected application/json", "bad_media_type");
            if (settings.readOnly && op != "call" && op != "status" && op != "simulate" && op != "discover")
                fail(503, "Writes unavailable on recovery snapshot", "recovery_read_only");
        }
        return {post ? "POST" : "GET", path, req.getPath().getQuery(), req.getBody(), op, cost};
    }
    J process(Context& c, const Input& input)
    {
        const auto& op = input.op;
        const auto& path = input.path;
        const auto& method = input.method;
        const bool post = method == "POST";
        J body = parameters(input);
        if (settings.onDemand && settings.readOnly &&
            (post || (op != "health" && op != "metrics" && op != "demand")))
            fail(503, "Only offline reads are available during on-demand recovery", "recovery_blocked");
        if (op == "demand")
        {
            if (!post) return demandIndex(c, method, body, settings.demandScopes);
            if (!settings.rpcBudget) fail(503, "Configure RPC cost limits before indexing", "budget_required");
            std::lock_guard writer(demandWriter);
            return demandIndex(c, method, body, settings.demandScopes);
        }
        if (op == "watch-refresh")
        {
            fields(body, {"chain_id", "address"});
            check(body.at("chain_id") == c.chainId, "Wrong chain");
            auto owner = address(body.at("address"));
            if (!settings.rpcBudget) fail(503, "Configure RPC cost limits before indexing", "budget_required");
            std::lock_guard writer(writes);
            const auto head = tx::verifyChain(c, true);
            syncGraph(c, head, owner);
            return graphStatus(c, owner);
        }
        if (op == "live-calls")
        {
            if (!post) return liveCalls(c, method, body);
            std::lock_guard writer(indexing);
            return liveCalls(c, method, body);
        }
        if (op == "events" || op == "event-index" || op == "event-changes")
        {
            if (!events) fail(404, "Event index is disabled", "not_found");
            return events->run(post, path, body);
        }
        c.relay = settings.relayAllowed() && !settings.readOnly &&
                  row(c.db, "SELECT hold FROM evm_lineage WHERE hold IS NOT NULL").is_null();
        if (op == "health" || op == "metrics" || op == "ready")
        {
            fields(body, {});
            if (op == "health") return {{"status", "ok"}, {"chain_id", c.chainId}, {"compilers", compilers}};
            const auto load = admission.snapshot();
            J result = op == "metrics" ? stats.snapshot(settings, c, load.active) : stats.ready(settings, c, load.active);
            if (events)
            {
                result["queue"]["active"] = load.active;
                result["queue"]["event_outstanding"] = load.eventOutstanding;
                result["queue"]["event_backlog"] = load.eventBacklog;
                result["queue"]["outstanding"] = load.outstanding;
                auto status = events->run(false, "/event-index", J::object());
                if (op == "ready" && !settings.onDemand && (status.at("sync").at("phase") == "degraded" ||
                                      status.at("sync").at("phase") == "pending" ||
                                      status.at("sync").at("phase") == "catching_up"))
                {
                    result["ready"] = false;
                    result["alerts"].push_back("events_incomplete");
                }
                result["events"] = std::move(status);
            }
            return result;
        }
        if (op == "compile")
        {
            if (settings.mode == "off") fail(403, "Use locally compiled bytecode", "compiler_disabled");
            std::unique_lock compiling(compileLock, std::try_to_lock);
            if (!compiling) fail(429, "Compiler busy", "compiler_busy");
            auto artifact = compileContract(body, settings.mode);
            std::lock_guard write(writes);
            rememberCompilation(c, artifact);
            return artifact;
        }
        if (op == "index" || op == "execution" || op == "observations" || op == "creations" || op == "simulate")
        {
            if (op != "simulate") verifyChain(c);
            if (post && op == "index")
            {
                J result;
                {
                    std::lock_guard writer(indexing);
                    result = history(c, method, path, body);
                }
                std::lock_guard lock(writes);
                syncLedger(c);
                return result;
            }
            return history(c, method, path, body);
        }
        if (op == "watch" || op == "deployments" || op == "dependencies" || op == "follow" || op == "discover")
        {
            if (op == "discover") assertProfile(c);
            if (op != "watch" || post) verifyChain(c);
            std::unique_lock lock(writes, std::defer_lock);
            if (post && op != "discover") lock.lock();
            return graph(c, method, path, body);
        }
        if (op == "prepare" && c.chainId != 31337)
            check(body.contains("idempotency_key") && body["idempotency_key"].is_string(), "idempotency_key required");
        std::unique_lock lock(writes, std::defer_lock);
        if (op != "call") lock.lock();
        return transactions(c, path, body);
    }
    asio::awaitable<http::Response> run(Input input)
    {
        Context* c;
        {
            std::lock_guard g(freeLock);
            c = available.back();
            available.pop_back();
        }
        const auto start = Clock::now();
        http::Response res;
        try
        {
            res = reply(200, process(*c, input));
        }
        catch (const Error& e)
        {
            res = problem(e);
        }
        catch (const J::exception&)
        {
            res = problem(Error(400, "Malformed or incomplete request"));
        }
        catch (...)
        {
            res = problem(Error(500, "Contracts request failed", "internal_error"));
        }
        {
            std::lock_guard g(freeLock);
            available.push_back(c);
        }
        stats.track(input.method + " " + input.op,
                    static_cast<int>(res.getCode()),
                    input.cost,
                    std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());
        co_return res;
    }
    void poll(std::stop_token token)
    {
        auto& c = initial.ctx;
        Context scan = c;
        scan.rpc = settings.indexPrimary.call;
        scan.reference = settings.indexControl.call;
        scan.callCode = settings.indexPrimary.callCode;
        std::mutex delay;
        std::unique_lock wait(delay);
        auto next = Clock::now();
        auto job = [&](std::string label, auto fn)
        {
            stats.startJob(label);
            try
            {
                fn();
                stats.job(label, true);
            }
            catch (...)
            {
                stats.job(label, false);
            }
        };
        while (!token.stop_requested())
        {
            bool backlog = false;
            if (Clock::now() >= next)
            {
                job("ledger",
                    [&]
                    {
                        std::lock_guard g(writes);
                        syncLedger(c);
                    });
                job("graph",
                    [&]
                    {
                        std::lock_guard g(writes);
                        verifyChain(c);
                        syncGraph(c, tip(c).at("number"));
                    });
                next = Clock::now() + std::chrono::milliseconds(settings.interval);
            }
            if (c.profileEnabled || c.receiptsOnly)
                job("history",
                    [&]
                    {
                        std::lock_guard g(indexing);
                        verifyChain(scan);
                        const auto state =
                            history(scan, "POST", "/index", {{"chain_id", c.chainId}, {"max_blocks", 32}});
                        const auto n = state.at("scanned_through").is_null()
                                           ? c.startBlock
                                           : state.at("scanned_through").get<int64_t>() + 1;
                        backlog = state.at("source_state") == "current" && !state.at("complete").get<bool>() &&
                                  n <= state.at("tip") && state.at("failed_block") != n;
                        if (state.contains("selection") && state.at("source_state") == "current" && n > state.at("tip"))
                        {
                            const auto& selection = state.at("selection");
                            backlog = selection.at("pending") > 0 && selection.at("retry_after_ms") == 0;
                        }
                    });
            wake.wait_for(
                wait, token, backlog ? 1ms : std::chrono::milliseconds(settings.interval), [] { return false; });
        }
    }

public:
    Service(uint64_t chain, unsigned port)
        : settings(chain, port)
        , stats(settings)
        , remaining(settings.rpm)
        , units(settings.units)
        , initial(settings, true)
    {
        for (int i = 0; i < 6; ++i)
        {
            connections.push_back(std::make_unique<Connection>(settings));
            available.push_back(&connections.back()->ctx);
        }
        if (settings.eventsEnabled) events = std::make_unique<EventService>(settings, stats);
        if (settings.interval) scanner = std::jthread([this](std::stop_token t) { poll(t); });
    }
    ~Service()
    {
        scanner.request_stop();
        wake.notify_all();
        if (scanner.joinable()) scanner.join();
        workers.join();
    }
    asio::awaitable<http::Response> handle(const http::Request& request)
    {
        Input input;
        EventAdmission::Ticket ticket;
        try
        {
            input = authorize(request, ticket);
        }
        catch (const Error& e)
        {
            stats.track("denied", e.status, 0, 0);
            co_return problem(e);
        }
        co_return co_await asio::co_spawn(workers, run(std::move(input)), asio::use_awaitable);
    }
};
} // namespace
bool enabled() { return std::getenv("DCN_CONTRACTS_RPC") != nullptr; }
void mount(server::Server& server, uint64_t chainId, unsigned port)
{
    auto svc = std::make_shared<Service>(chainId, port);
    server.mount(
        "/contracts",
        [svc](const http::Request& request, auto, auto) { return svc->handle(request); },
        2 * 1024 * 1024);
}
} // namespace dcn::contracts
