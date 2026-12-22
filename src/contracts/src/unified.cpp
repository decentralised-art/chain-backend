#include "unified.hpp"

#include "compiler.hpp"
#include "contracts.hpp"
#include "crypto.hpp"
#include "demand.hpp"
#include "demand_handoff.hpp"
#include "demand_journal.hpp"
#include "demand_queue.hpp"
#include "event_admission.hpp"
#include "event_service.hpp"
#include "graph.hpp"
#include "history.hpp"
#include "live_calls.hpp"
#include "team_ledger.hpp"
#include "tx.hpp"
#include "tx_internal.hpp"

#include <charconv>
#include <condition_variable>
#include <cstdio>
#include <optional>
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
    DemandOwner credential;
    J scopes;
    std::string client, jobId;
    std::string requestId = base64url(crypto::randomBytes(16));
    bool localGraph = false;
    Clock::time_point cacheQueuedAt {};
    bool cachedRead() const { return method == "GET" && (op == "demand" || localGraph); }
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
http::Response wireReply(int code, const std::string& encoded)
{
    http::Response res;
    res.setCode(static_cast<http::Code>(code))
        .setVersion("HTTP/1.1")
        .setHeader(Header::RequestId, base64url(crypto::randomBytes(16)))
        .setHeader(Header::Connection, "close")
        .setHeader(Header::ContentType, "application/json; charset=utf-8")
        .setHeader(Header::CacheControl, "no-store")
        .setHeader(Header::NoSniff, "nosniff")
        .setBodyWithContentLength(encoded);
    return res;
}
http::Response reply(int code, const J& value)
{
    auto res = wireReply(code, value.dump(-1, ' ', false, J::error_handler_t::replace));
    if (value.is_object() && value.contains("retry_after_seconds") &&
        value.at("retry_after_seconds").is_number_integer())
        res.setHeader(Header::RetryAfter, value.at("retry_after_seconds").dump());
    return res;
}
http::Response problem(const Error& e)
{
    J reason = {{"message", e.what()}, {"code", e.code}};
    if (e.retryAfterSeconds > 0)
        reason["retry_after_seconds"] = e.retryAfterSeconds;
    else if (e.code == "demand_queue_full" || e.code == "ready_busy")
        reason["retry_after_seconds"] = 1;
    else if (e.code == "rpc_rate_limited" || e.code == "busy" || e.code == "rpc_method_unavailable" ||
             e.code == "trace_unavailable")
        reason["retry_after_seconds"] = 60;
    else if (e.code == "rpc_timeout" || e.code == "node_unavailable" || e.code == "reference_unavailable")
        reason["retry_after_seconds"] = 2;
    return reply(e.status, reason);
}
http::Response requestFailure()
{
    try
    {
        throw;
    }
    catch (const Error& e)
    {
        return problem(e);
    }
    catch (const J::exception&)
    {
        return problem(Error(400, "Malformed or incomplete request"));
    }
    catch (...)
    {
        return problem(Error(500, "Contracts request failed", "internal_error"));
    }
}
struct Submission
{
    std::shared_ptr<DemandQueue::Job> job;
    bool detached = false;
    bool automatic = false;
    J replay;
};
class Service
{
    Settings settings;
    Stats stats;
    int remaining, units, operators = 60, liveness = 60;
    Clock::time_point window = Clock::now();
    EventAdmission admission, demandAdmission;
    CachedReadAdmission cachedAdmission;
    std::mutex budget, writes, indexing, compileLock, readiness;
    DemandQueue demands;
    std::optional<DemandJournal> journal;
    std::optional<TeamLedger> team;
    std::mutex scheduling;
    std::atomic_bool ledgerHealthy {true};
    struct Waiting
    {
        std::shared_ptr<DemandQueue::Job> job;
        std::shared_ptr<RpcBudget::Reservation> reservation;
    };
    std::map<std::string, Waiting> waiting;
    std::optional<DemandHandoff> handoff;
    Connection initial, demandConnection;
    std::vector<std::unique_ptr<Connection>> connections;
    std::mutex freeLock;
    std::vector<Context*> available;
    // RPC-backed writes may serialize for a long time. Keep both execution
    // slots and admission capacity for offline cache reads and monitoring.
    static constexpr int generalThreads = 6, cacheThreads = 2, probeThreads = 2;
    asio::thread_pool workers {generalThreads}, cacheWorkers {cacheThreads}, probeWorkers {probeThreads};
    asio::thread_pool demandSubmit {1}, demandWork {1};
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
        const auto project = single(Header::Project);
        DemandOwner owner;
        J scopes;
        std::string client;
        if (team && key.starts_with("dcn2_"))
        {
            owner = team->authorize(key, project, scopes);
            client = owner.client();
        }
        else
        {
            size_t index = settings.grants.size();
            for (size_t i = 0; i < settings.grants.size(); ++i)
                if (crypto::equalConstantTime(key, settings.grants.at(i).at("key").get_ref<const std::string&>()))
                    index = i;
            if (index == settings.grants.size()) fail(401, "Contracts API key required", "unauthorized");
            const auto& grant = settings.grants.at(index);
            if (!project.empty() && project != settings.base.project) fail(403, "Wrong project", "project_mismatch");
            owner = DemandOwner(index);
            client = grant.at("client").get<std::string>();
            scopes = grant.at("scopes");
        }
        if (!req.getHeader(Header::TransferEncoding).empty()) fail(400, "Use Content-Length");
        const auto path = req.getPath().getFullPath().substr(10);
        if (path.empty() || !path.starts_with('/')) fail(404, "Unknown route", "not_found");
        const auto op = path.substr(1, path.find('/', 1) - 1);
        const bool post = req.getMethod() == http::Method::POST;
        if (!post && req.getMethod() != http::Method::GET) fail(405, "Unsupported method", "bad_method");
        static const std::set<std::string> posts = {"demand",
                                                    "cancel",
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
                                                   "jobs",
                                                   "capabilities",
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
        { return std::find(scopes.begin(), scopes.end(), permission) != scopes.end(); };
        const bool monitor =
            !post && (op == "metrics" || op == "ready" || op == "health") && (has("monitor") || has("admin"));
        Input input {post ? "POST" : "GET",
                     path,
                     req.getPath().getQuery(),
                     req.getBody(),
                     op,
                     0,
                     owner,
                     scopes,
                     std::move(client),
                     {}};
        if (!post && (op == "dependencies" || op == "observations"))
        {
            const auto body = parameters(input);
            if (body.contains("scope"))
            {
                check(body.at("scope") == "demand" && path.starts_with("/" + op + "/"), "Invalid scope or path");
                input.localGraph = true;
            }
        }
        if (!post && op == "demand")
        {
            const auto body = parameters(input);
            if (body.contains("job_id"))
            {
                fields(body, {"job_id"});
                input.jobId = body.at("job_id").get<std::string>();
                check(!input.jobId.empty(), "Expected a demand job identifier");
            }
        }
        static const std::map<std::string, std::string> names = {{"demand", "follow"},
                                                                 {"watch-refresh", "follow"},
                                                                 {"live-calls", "admin"},
                                                                 {"index", "admin"},
                                                                 {"event-index", "admin"},
                                                                 {"watch", "follow"},
                                                                 {"status", "confirm"},
                                                                 {"call", "read"},
                                                                 {"discover", "read"}};
        const bool jobRoute = op == "jobs" || op == "cancel";
        const bool catalog = op == "capabilities";
        // Services keys are limited to durable jobs and offline reads. Unscoped
        // graph queries, relay, probes and administrative calls are excluded.
        if (owner.managed() && !(catalog || jobRoute || op == "demand" || input.localGraph))
            fail(403, "Route unavailable for managed keys", "forbidden");
        const std::string scope = jobRoute               ? "follow"
                                  : monitor              ? (has("monitor") ? "monitor" : "admin")
                                  : !input.jobId.empty() ? "follow"
                                  : !post                ? (op == "metrics" ? "admin" : "read")
                                  : names.contains(op)   ? names.at(op)
                                                         : op;
        if (!catalog && !has(scope) &&
            !(scope == "follow" && (op == "demand" || op == "watch-refresh" || jobRoute) && has("admin")))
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
        if (input.cachedRead()) check(input.raw.empty(), "Cached GET requests cannot contain a body");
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
                liveness = 60;
                window = now;
            }
            if (monitor && op == "health")
            {
                if (liveness <= 0) fail(429, "Health probe budget exceeded", "busy");
                --liveness;
            }
            else if (monitor)
            {
                if (operators <= 0 || !(ticket = admission.tryAcquire(false, true)))
                    fail(429, "Monitoring budget exceeded", "busy");
                --operators;
            }
            else
            {
                const bool demandPost = post && op == "demand";
                if (remaining <= 0 || units < cost) fail(429, "Project request budget exceeded", "busy");
                if (input.cachedRead())
                {
                    ticket = cachedAdmission.acquire();
                    input.cacheQueuedAt = now;
                }
                else if (!(ticket = (demandPost ? demandAdmission : admission).tryAcquire(feed)))
                {
                    if (demandPost) fail(429, "On-demand queue full", "demand_queue_full");
                    fail(429, "Project request capacity exceeded", "busy");
                }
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
        input.cost = cost;
        return input;
    }
    J process(Context& c, const Input& input)
    {
        const auto& op = input.op;
        const auto& path = input.path;
        const auto& method = input.method;
        const bool post = method == "POST";
        J body = parameters(input);
        if (op == "capabilities")
        {
            fields(body, {});
            const auto& scopes = input.scopes;
            const auto has = [&](const std::string& scope)
            { return std::find(scopes.begin(), scopes.end(), scope) != scopes.end(); };
            const bool enabled = journal.has_value() && ledgerHealthy && (has("follow") || has("admin"));
            J info = {{"chain_id", c.chainId},
                      {"project", input.credential.managed() ? input.credential.project : c.project},
                      {"scopes", scopes},
                      {"read_only", settings.readOnly},
                      {"demand",
                       {{"submit", enabled},
                        {"cached_read", has("read")},
                        {"history", enabled},
                        {"cancel", enabled},
                        {"idempotency", enabled},
                        {"retention_seconds", 86400},
                        {"result_cache_bytes", 67108864},
                        {"max_history_jobs", 50000},
                        {"max_request_receipts", 100000},
                        {"max_range_blocks", 2048},
                        {"max_page_size", 500},
                        {"max_active", 32},
                        {"max_per_client", 8},
                        {"limits", J::array({"max_rpc_calls", "max_rpc_cu"})},
                        {"restart", "resume_undispatched_only"}}},
                      {"graph", {{"demand", has("read")}, {"complete", false}, {"quality", has("read")},
                                 {"trace_reference_configured", static_cast<bool>(c.reference)}}},
                      {"compile", has("compile") && settings.mode != "off" && !settings.readOnly},
                      {"simulate", has("simulate") && !(settings.readOnly && settings.onDemand)},
                      {"relay",
                       has("send") && !settings.readOnly && settings.relayAllowed() &&
                           row(c.db, "SELECT hold FROM evm_lineage WHERE hold IS NOT NULL").is_null()},
                      {"events", !input.credential.managed() && has("read") && settings.eventsEnabled &&
                                     !(settings.onDemand && settings.readOnly)},
                      {"cache_read_limit", settings.cacheReadLimit},
                      {"cache_queue_ms", settings.cacheQueueMs}};
            if (enabled) info["demand"]["pricing"] = settings.rpcBudget->pricing();
            return info;
        }
        if (op == "jobs" || op == "cancel")
        {
            if (!journal) fail(503, "Durable job service unavailable", "jobs_unavailable");
            if (op == "jobs") return journal->history(input.credential, body);
            fields(body, {"job_id"});
            const auto id = body.at("job_id").get<std::string>();
            std::lock_guard lock(scheduling);
            auto state = journal->cancel(input.credential, id, input.requestId);
            if (state.at("state") == "cancelled") demands.markCancelled(input.credential, id);
            if (auto it = waiting.find(id); it != waiting.end())
            {
                auto cancelled = it->second.job;
                waiting.erase(it);
                demands.finish(
                    cancelled, {}, std::make_exception_ptr(Error(409, "Demand job cancelled", "job_cancelled")));
            }
            return state;
        }
        if (input.localGraph)
            return op == "dependencies" ? graph(c, method, path, body) : history(c, method, path, body);
        if (settings.onDemand && settings.readOnly && (post || (op != "health" && op != "metrics" && op != "demand")))
            fail(503, "Only offline reads are available during on-demand recovery", "recovery_blocked");
        if (op == "demand")
        {
            check(!post, "Demand writes require admission", 500);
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
        if (op == "metrics" || op == "ready")
        {
            fields(body, {});
            std::unique_lock probing(readiness, std::defer_lock);
            if (op == "ready" && !probing.try_lock()) fail(429, "Readiness check in progress", "ready_busy");
            if (op == "ready" && !ledgerHealthy)
                fail(503, "Restart required for job recovery", "job_store_unavailable");
            auto load = admission.snapshot();
            const auto cached = cachedAdmission.snapshot();
            const int cachedOutstanding = cached.at("outstanding").get<int>();
            load.active += std::min(cachedOutstanding, cacheThreads);
            load.outstanding += cachedOutstanding;
            J result =
                op == "metrics" ? stats.snapshot(settings, c, load.active) : stats.ready(settings, c, load.active);
            result["queue"]["demand"] = demands.snapshot();
            result["queue"]["demand"]["handoff_enabled"] = handoff.has_value();
            result["queue"]["demand"]["durable"] = journal.has_value();
            result["queue"]["demand"]["store_healthy"] = ledgerHealthy.load();
            result["queue"]["cache_reads"] = cached;
            result["queue"]["cache_reads"]["workers"] = cacheThreads;
            if (events)
            {
                result["queue"]["active"] = load.active;
                result["queue"]["event_outstanding"] = load.eventOutstanding;
                result["queue"]["event_backlog"] = load.eventBacklog;
                result["queue"]["outstanding"] = load.outstanding;
                auto status = events->run(false, "/event-index", J::object());
                if (op == "ready" && !settings.onDemand &&
                    (status.value("stale", false) || status.at("sync").at("phase") == "degraded" ||
                     status.at("sync").at("phase") == "pending" || status.at("sync").at("phase") == "catching_up"))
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
            artifact.erase("metadata_source_hashes");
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
    static http::Response storedReply(const J& stored)
    {
        const auto& id = stored.at("job_id");
        if (stored.at("finished_at").is_null())
            return reply(202, {{"job_id", id}, {"state", stored.at("state")}, {"retry_after_seconds", 1}});
        if (stored.at("http_status") == 200)
        {
            if (stored.at("result").is_null())
                return problem(Error(409, "Original result evicted. No RPC was repeated", "job_result_evicted"));
            return wireReply(200, stored.at("result").get_ref<const std::string&>());
        }
        Error failure(stored.at("http_status"), stored.at("message"), stored.at("code"));
        failure.retryAfterSeconds = stored.at("retry");
        return problem(failure);
    }
    void execute(const std::shared_ptr<DemandQueue::Job>& job, const J& body)
    {
        std::string data;
        std::optional<Error> failure;
        try
        {
            std::shared_ptr<RpcBudget::Reservation> reservation;
            {
                std::lock_guard lock(scheduling);
                auto it = waiting.find(job->id);
                if (it == waiting.end()) return;
                reservation = std::move(it->second.reservation);
                waiting.erase(it);
                check(journal->start(job->id), "Unexpected job state", 503);
                job->running = true;
            }
            RpcBudget::Scope scope(
                job->client,
                std::move(reservation),
                [this, job](const std::string& method, bool ref, int64_t cu)
                {
                    if (job->credential().managed())
                        journal->debit(job->id, ref, cu, [&](int64_t attempt)
                        { team->charge(job->credential(), job->id, attempt, method, cu, ref); });
                    else
                        journal->debit(job->id, ref, cu);
                },
                [this, job]
                {
                    journal->checkpoint(job->id);
                    if (job->credential().managed()) team->checkpoint(job->credential());
                });
            stats.startJob("demand");
            const auto result = demandIndex(demandConnection.ctx,
                                            "POST",
                                            body,
                                            settings.demandScopes,
                                            [this](const std::string& method, const std::string& reason)
                                            { stats.observeTrace(method, reason); });
            data = result.dump(-1, ' ', false, J::error_handler_t::replace);
        }
        catch (const Error& e)
        {
            failure = e;
        }
        catch (...)
        {
            failure.emplace(500, "Contracts request failed", "internal_error");
        }
        std::lock_guard lock(scheduling);
        try
        {
            journal->finish(job->id, data, failure ? &*failure : nullptr);
        }
        catch (const Error& e)
        {
            failure = e;
        }
        catch (...)
        {
            failure.emplace(503, "Failed to persist job", "job_store_unavailable");
        }
        if (failure && failure->code == "job_store_unavailable")
        {
            try
            {
                journal->finish(job->id, {}, &*failure);
            }
            catch (const Error& e)
            {
                if (e.code != "job_cancelled") ledgerHealthy = false;
            }
            catch (...)
            {
                ledgerHealthy = false;
            }
        }
        stats.job("demand", !failure);
        demands.finish(job, std::move(data), failure ? std::make_exception_ptr(*failure) : nullptr);
    }
    void schedule(const std::shared_ptr<DemandQueue::Job>& job,
                  J query,
                  std::shared_ptr<RpcBudget::Reservation> reservation)
    {
        waiting.emplace(job->id, Waiting {job, std::move(reservation)});
        try
        {
            asio::post(demandWork, [this, job, body = std::move(query)] { execute(job, body); });
        }
        catch (...)
        {
            waiting.erase(job->id);
            throw;
        }
    }
    void recoverJobs(bool enabled)
    {
        std::lock_guard lock(scheduling);
        for (const auto& item : journal->recover(enabled))
        {
            DemandOwner owner;
            if (item.contains("team"))
            {
                const auto& pin = item.at("team");
                owner = DemandOwner(pin.at("project"), pin.at("key"), pin.at("version"));
            }
            else
                owner = DemandOwner(item.at("credential").get<size_t>());
            const auto id = item.at("job_id").get<std::string>();
            const auto client = owner.managed() ? owner.client()
                                                : settings.grants.at(owner.grant).at("client").get<std::string>();
            const auto key = item.at("canonical").get<std::string>() + ":" +
                             (item.at("idem").is_null() ? "" : item.at("idem").get<std::string>());
            std::shared_ptr<DemandQueue::Job> job;
            try
            {
                if (owner.managed()) team->checkpoint(owner);
                auto submission = demands.admit(owner, client, key, true, id);
                check(submission.launch, "Duplicate recovered job", 503);
                job = submission.job;
                auto query = J::parse(item.at("payload").get_ref<const std::string&>());
                check(J::array({demandKey(settings.base, query), item.at("max_calls"), item.at("max_cu")}).dump() ==
                          item.at("canonical").get<std::string>(),
                      "Job configuration changed",
                      409);
                schedule(job, std::move(query), settings.rpcBudget->reserve(client));
            }
            catch (const Error& e)
            {
                journal->finish(id, {}, &e);
                if (job) demands.finish(job, {}, std::current_exception(), false);
            }
        }
    }
    asio::awaitable<Submission> submit(Input input)
    {
        if (!settings.rpcBudget || !journal) fail(503, "Configure RPC cost limits before indexing", "budget_required");
        auto body = parameters(input);
        check(!body.contains("async") || body.at("async").is_boolean(), "Expected boolean async");
        const bool automatic = !body.contains("async");
        const bool detached = body.value("async", false);
        body.erase("async");
        DemandEnvelope e(settings.base, std::move(body));
        std::lock_guard lock(scheduling);
        if (!ledgerHealthy) fail(503, "Job recovery required", "job_store_unavailable");
        if (input.credential.managed()) team->checkpoint(input.credential);
        J prior = journal->replay(input.credential, e, input.requestId);
        if (!prior.is_null()) co_return Submission {nullptr, detached, automatic, std::move(prior)};
        auto [job, launch] =
            demands.admit(input.credential, input.client, journal->coalescingKey(input.credential, e), detached);
        if (!launch)
            journal->joined(input.requestId, job->id);
        else
        {
            bool recorded = false;
            try
            {
                auto reservation = settings.rpcBudget->reserve(input.client);
                journal->create(input.credential, e, input.requestId, job->id);
                recorded = true;
                schedule(job, std::move(e.query), std::move(reservation));
            }
            catch (...)
            {
                demands.finish(job, {}, std::current_exception(), false);
                if (recorded)
                {
                    Error failure(503, "Could not schedule job", "job_store_unavailable");
                    journal->finish(job->id, {}, &failure);
                }
                throw;
            }
        }
        co_return Submission {std::move(job), detached, automatic, nullptr};
    }
    asio::awaitable<http::Response> demandPost(Input input)
    {
        const auto start = Clock::now();
        const int cost = input.cost;
        const auto requestId = input.requestId;
        std::string id;
        http::Response res;
        try
        {
            auto submission = co_await asio::co_spawn(demandSubmit, submit(std::move(input)), asio::use_awaitable);
            if (!submission.replay.is_null())
            {
                id = submission.replay.at("job_id").get<std::string>();
                res = storedReply(submission.replay);
            }
            else
            {
                const auto& job = submission.job;
                id = job->id;
                if (!submission.detached)
                {
                    // Yield the HTTP executor while the single writer owns the RPC and database work.
                    asio::steady_timer wait(co_await asio::this_coro::executor);
                    while (!job->ready())
                    {
                        if (submission.automatic && demands.detachIfSlow(job, Clock::now() - start))
                        {
                            submission.detached = true;
                            break;
                        }
                        wait.expires_after(20ms);
                        co_await wait.async_wait(asio::use_awaitable);
                    }
                }
                res = submission.detached ? reply(202, job->pending()) : wireReply(200, job->result.get());
            }
        }
        catch (...)
        {
            res = requestFailure();
        }
        res.setHeader(Header::RequestId, requestId);
        if (!id.empty()) res.setHeader(Header::JobId, id);
        stats.track("POST demand",
                    static_cast<int>(res.getCode()),
                    cost,
                    std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());
        co_return res;
    }
    asio::awaitable<http::Response> run(Input input)
    {
        Context* c;
        {
            std::lock_guard g(freeLock);
            c = available.back();
            available.pop_back();
        }
        const auto start = input.cachedRead() ? input.cacheQueuedAt : Clock::now();
        http::Response res;
        try
        {
            if (input.cachedRead()) cachedAdmission.checkWait(Clock::now() - start);
            RpcBudget::Scope scope(input.client);
            if (!input.jobId.empty())
            {
                const auto stored = journal ? journal->poll(input.credential, input.jobId) : J(nullptr);
                if (!ledgerHealthy && !stored.is_null() && stored.at("finished_at").is_null())
                    fail(503, "Job recovery required", "job_store_unavailable");
                if (!stored.is_null())
                    res = storedReply(stored);
                else
                {
                    const auto job = demands.find(input.credential, input.jobId);
                    res = job->ready() ? wireReply(200, job->result.get()) : reply(202, job->pending());
                }
                res.setHeader(Header::JobId, input.jobId);
            }
            else
                res = reply(200, process(*c, input));
        }
        catch (...)
        {
            res = requestFailure();
        }
        {
            std::lock_guard g(freeLock);
            available.push_back(c);
        }
        res.setHeader(Header::RequestId, input.requestId);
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
        , cachedAdmission(settings.cacheReadLimit, settings.cacheQueueMs)
        , initial(settings, true)
        , demandConnection(settings)
    {
        for (int i = 0; i < generalThreads + cacheThreads + probeThreads; ++i)
        {
            connections.push_back(std::make_unique<Connection>(settings));
            available.push_back(&connections.back()->ctx);
        }
        if (settings.eventsEnabled) events = std::make_unique<EventService>(settings, stats);
        if (const auto* path = std::getenv("DCN_DEMAND_HANDOFF"); path && !settings.readOnly)
        {
            const auto* mode = std::getenv("DCN_SERVICE_MODE");
            check(mode && std::string_view(mode) == "contracts",
                  "Demand handoff requires a dedicated Contracts service");
            handoff.emplace(path, settings.base.project, settings.base.chainId, settings.dbPath, settings.grants);
            handoff->consume(demands);
        }
        if (const auto* path = std::getenv("DCN_TEAM_DB"))
        {
            const auto* mode = std::getenv("DCN_SERVICE_MODE");
            check(mode && std::string_view(mode) == "contracts" && settings.onDemand &&
                      (settings.readOnly || settings.rpcBudget),
                  "Services keys require a budgeted dedicated on-demand Contracts service");
            for (const auto& grant : settings.grants)
                check(!grant.at("key").get_ref<const std::string&>().starts_with("dcn2_"),
                      "The dcn2_ namespace is reserved for Services credentials");
            // The dispatch callback and its active job live on this worker thread.
            demandConnection.ctx.parallelRpc = false;
            team.emplace(path, settings.readOnly);
        }
        if (!settings.readOnly && settings.rpcBudget)
        {
            auto lineage = row(initial.ctx.db, "SELECT uuid FROM evm_lineage").at("uuid").get<std::string>();
            const auto binding = row(initial.ctx.db, "PRAGMA guard.application_id").at("application_id");
            check(binding == 0 || binding == 1145261642, "Unexpected recovery journal application", 503);
            journal.emplace(settings.journalPath + ".jobs.sqlite",
                            settings.base.project,
                            settings.base.chainId,
                            lineage,
                            settings.grants,
                            binding != 0,
                            team ? &*team : nullptr);
            if (binding == 0) sql(initial.ctx.db, "PRAGMA guard.application_id=1145261642");
            settings.rpcBudget->reclaimJobs(lineage);
            recoverJobs(row(initial.ctx.db, "SELECT hold FROM evm_lineage WHERE hold IS NOT NULL").is_null());
        }
        if (settings.interval) scanner = std::jthread([this](std::stop_token t) { poll(t); });
    }
    ~Service()
    {
        scanner.request_stop();
        wake.notify_all();
        if (scanner.joinable()) scanner.join();
        workers.join();
        cacheWorkers.join();
        probeWorkers.join();
        demandSubmit.join();
        demandWork.stop();
        demandWork.join();
        if (handoff)
        {
            try
            {
                handoff->save(demands);
            }
            catch (...)
            {
                std::fputs("Could not save completed demand jobs for handoff\n", stderr);
            }
        }
    }
    asio::awaitable<http::Response> handle(const http::Request& request)
    {
        Input input;
        EventAdmission::Ticket ticket;
        try
        {
            input = authorize(request, ticket);
            if (input.op == "health")
            {
                fields(parameters(input), {});
                stats.track("GET health", 200, input.cost, 0);
                co_return reply(200, {{"status", "ok"}, {"chain_id", settings.base.chainId}, {"compilers", compilers}});
            }
        }
        catch (const Error& e)
        {
            stats.track("denied", e.status, 0, 0);
            co_return problem(e);
        }
        if (input.method == "POST" && input.op == "demand") co_return co_await demandPost(std::move(input));
        auto& executor = input.cachedRead()                             ? cacheWorkers
                         : input.op == "metrics" || input.op == "ready" ? probeWorkers
                                                                        : workers;
        co_return co_await asio::co_spawn(executor, run(std::move(input)), asio::use_awaitable);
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
