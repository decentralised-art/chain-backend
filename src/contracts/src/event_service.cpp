#include "event_service.hpp"

#include "event_index.hpp"

#include <algorithm>
#include <chrono>

namespace dcn::contracts
{
using namespace std::chrono_literals;

EventService::EventService(const Settings& s, Stats& metrics)
    : settings(s)
    , stats(metrics)
    , db(openDB(s.eventPath, s.readOnly))
    , source(s.base)
    , providers(source, s.eventStandbys, std::chrono::milliseconds(s.eventCooldownMs))
    , state({{"phase", s.readOnly ? "snapshot" : "pending"},
             {"poll_ms", s.eventInterval},
             {"batch_blocks", s.eventBatch},
             {"keep_blocks", s.eventRetention},
             {"last_success_ms", nullptr},
             {"last_failure_ms", nullptr},
             {"failure_code", nullptr},
             {"consecutive_failures", 0}})
{
    source.db = db.get();
    source.startBlock = s.eventStart;
    if (source.startBlock < 0)
    {
        // Pick a recent starting point only on first use. Never jump over a gap after downtime.
        const bool exists = !row(source.db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='event_state'").is_null();
        if (exists)
            source.startBlock = row(source.db, "SELECT start FROM event_state WHERE id=1").at("start").get<int64_t>();
        else
        {
            check(!s.readOnly, "Event state is missing in snapshot");
            source.startBlock = s.eventRetention
                                    ? std::max<int64_t>(0, providers.recent(source)
                                                               - s.eventRetention + 1)
                                    : 0;
        }
    }
    if (s.readOnly)
    {
        const auto identity = row(source.db, "SELECT chain_id,genesis,start FROM event_state WHERE id=1");
        check(identity.is_object() && identity.at("chain_id") == source.chainId &&
                  identity.at("genesis") == source.genesisHash && identity.at("start") == source.startBlock,
              "Snapshot event index belongs to another chain or range");
    }
    else
    {
        sql(source.db, "PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL; PRAGMA foreign_keys=ON");
        initEventIndex(source);
        if (s.eventInterval) worker = std::jthread([this](std::stop_token t) { poll(t); });
    }
}
EventService::~EventService()
{
    worker.request_stop();
    wake.notify_all();
    if (worker.joinable()) worker.join();
}
J EventService::snapshot()
{
    std::lock_guard g(health);
    return state;
}
void EventService::report(const std::string& code, bool more)
{
    const bool success = code.empty();
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::system_clock::now().time_since_epoch()).count();
    stats.job("events", success);
    {
        std::lock_guard lock(stats.guard);
        stats.totals["jobs"]["events"]["providers"] = providers.snapshot();
    }
    std::lock_guard g(health);
    state[success ? "last_success_ms" : "last_failure_ms"] = now;
    state["failure_code"] = success ? J(nullptr) : J(code);
    state["phase"] = !success ? "degraded" : more ? "catching_up" : "current";
    state["consecutive_failures"] = success ? 0 : state.at("consecutive_failures").get<int64_t>() + 1;
}
J EventService::step(int64_t blocks)
{
    std::unique_lock lock(writer, std::try_to_lock);
    if (!lock) fail(409, "Event index is already synchronizing", "index_busy");
    stats.startJob("events");
    try
    {
        J result = providers.sync(source, blocks, settings.eventRetention);
        report({}, result.at("more").get<bool>());
        return result;
    }
    catch (const Error& e)
    {
        report(e.code, false);
        throw;
    }
    catch (...)
    {
        report("event_sync_failed", false);
        fail(503, "Event sync failed", "event_sync_failed");
    }
}
void EventService::poll(std::stop_token token)
{
    std::mutex timer;
    std::unique_lock lock(timer);
    const auto interval = std::chrono::milliseconds(settings.eventInterval);
    auto retry = interval;
    while (!token.stop_requested())
    {
        auto delay = interval;
        try
        {
            if (step(settings.eventBatch).at("more") == true) delay = 10ms;
            retry = interval;
        }
        catch (const Error& e)
        {
            if (e.code != "index_busy")
            {
                delay = retry;
                retry = std::min(retry * 2, std::max(interval, 60000ms));
            }
        }
        wake.wait_for(lock, token, delay, [] { return false; });
    }
}
J EventService::run(bool post, const std::string& path, const J& params)
{
    if (post)
    {
        if (settings.readOnly) fail(503, "Recovery mode is read-only", "recovery_read_only");
        fields(params, {"chain_id", "max_blocks"});
        if (params.contains("chain_id"))
            check(params.at("chain_id").is_number_integer() && params.at("chain_id") == source.chainId, "Wrong chain");
        const auto blocks = params.contains("max_blocks") ? params.at("max_blocks") : J(settings.eventBatch);
        check(blocks.is_number_integer() && blocks >= 1 && blocks <= 128, "Expected max_blocks from 1 to 128");
        return step(blocks.get<int64_t>());
    }
    auto reader = openDB(settings.eventPath, true);
    Context c = settings.base;
    c.startBlock = source.startBlock;
    c.db = reader.get();
    auto result = readEventIndex(c, path, params);
    if (path == "/event-index")
    {
        const auto tip = result.at("tip");
        const auto latest = row(c.db, "SELECT ts FROM event_blocks WHERE height=?", {tip});
        const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::system_clock::now().time_since_epoch()).count();
        result["block_timestamp"] = latest.is_null() ? J(nullptr) : latest.at("ts");
        result["age_seconds"] = latest.is_null() ? J(nullptr) : J(std::max<int64_t>(0, now - latest.at("ts").get<int64_t>()));
        result["stale"] = latest.is_null() || result.at("age_seconds") > std::max(60, settings.eventInterval / 500 + 30);
    }
    result["sync"] = snapshot();
    return result;
}
} // namespace dcn::contracts
