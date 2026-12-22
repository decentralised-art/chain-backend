#pragma once
#include "common.hpp"
#include "contracts_rpc.hpp"

#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
namespace dcn::contracts
{
using Database = std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)>;
struct Settings
{
    Context base;
    std::shared_ptr<RpcBudget> rpcBudget;
    bool onDemand = false;
    int demandScopes = 512;
    int cacheReadLimit = 128, cacheQueueMs = 2000;
    Provider primary, control, indexPrimary, indexControl;
    J grants = J::array(), profile = nullptr;
    std::string mode, stopFile, dbPath, journalPath;
    bool readOnly = false;
    bool eventsEnabled = false;
    std::string eventPath;
    std::vector<Provider> eventStandbys;
    int eventCooldownMs = 30000;
    int eventInterval = 0, eventStart = 0, eventBatch = 8, eventRetention = 7200;
    int interval = 5000, maxLag = 16, rpm = 300, units = 3000;
    std::vector<Database> leases;
    std::set<std::string> pt;
    Settings(uint64_t chain, unsigned port);
    bool relayAllowed() const;
};
Database openDB(const std::string& path, bool readOnly = false);
struct Connection
{
    Context ctx;
    Database db;
    Connection(const Settings&, bool startup = false);
};
J probe(Context&, const J&);
struct Stats
{
    std::mutex guard;
    J totals;
    J observations = J::object();
    int64_t lastProgress = 0, lastRevision = -1, lastHeight = -1;
    explicit Stats(const Settings&);
    void track(const std::string&, int status, int cost, int64_t duration);
    void startJob(const std::string&);
    void job(const std::string&, bool);
    void observeTrace(const std::string& method, const std::string& failure);
    J traceTimes();
    J snapshot(const Settings&, Context&, int active);
    J ready(const Settings&, Context&, int active);
};
} // namespace dcn::contracts
