#include "event_rpc.hpp"
#include "demand.hpp"
#include "graph.hpp"
#include "history.hpp"
#include "http_transport.hpp"
#include "live_calls.hpp"
#include "private_sqlite.hpp"
#include "tx.hpp"
#include "tx_recovery.hpp"
#include "unified.hpp"

#include <charconv>
#include <fstream>
#include <regex>
#include <sstream>

namespace dcn::contracts
{
namespace fs = std::filesystem;
namespace
{
std::string env(const char* name, const std::string& def = "")
{
    const auto* v = std::getenv(name);
    return v ? v : def;
}
int configInt(const char* key, int def, int min = 0, int max = 2147483647)
{
    auto x = env(key, std::to_string(def));
    int value = 0;
    auto [p, ec] = std::from_chars(x.data(), x.data() + x.size(), value);
    check(ec == std::errc {} && p == x.data() + x.size() && value >= min && value <= max, "Invalid setting");
    return value;
}
void makeRoot(const fs::path& dir)
{
    if (fs::create_directories(dir)) fs::permissions(dir, fs::perms::owner_all);
    check(!fs::is_symlink(dir) && fs::is_directory(dir), "Invalid state directory");
}
void selectProject(Settings& opts, unsigned port, const fs::path& dir)
{
    auto& c = opts.base;
    const auto inventory = J::parse(env("DCN_PROJECTS"));
    check(inventory.at("chain_id") == c.chainId && inventory.at("projects").is_array(), "Invalid inventory");
    std::set<std::string> names, wallets, secrets;
    std::set<unsigned> ports;
    for (auto& raw : inventory.value("pt_senders", J::array()))
    {
        const auto w = address(raw);
        check(wallets.insert(w).second, "Duplicate PT sender");
        opts.pt.insert(w);
    }
    J entries = J::array();
    for (auto& item : inventory.at("projects"))
    {
        const auto name = item.at("project").get<std::string>();
        const auto p = item.at("port");
        check(std::regex_match(name, std::regex("[A-Za-z0-9_-]{1,48}")) && names.insert(lower(name)).second &&
                  p.is_number_integer() && p > 0 && p < 65536 && ports.insert(p.get<unsigned>()).second,
              "Invalid project");
        std::set<std::string> senders;
        for (auto& raw : item.at("senders"))
        {
            auto w = address(raw);
            check(wallets.insert(w).second, "Dedicated sender required");
            senders.insert(w);
        }
        entries.push_back({{"project", name}, {"port", p}, {"senders", senders}});
        for (auto& grant : item.at("access"))
        {
            auto key = grant.at("secret").get<std::string>();
            check(std::regex_match(key, std::regex("DCN_KEY_[A-Z0-9_]+")) && secrets.insert(key).second,
                  "Invalid secret reference");
            if (name == c.project)
                opts.grants.push_back({{"key", env(key.c_str())}, {"scopes", grant.at("scopes")},
                                       {"client", grant.value("client", key)}});
        }
        if (name == c.project)
        {
            check(p == port, "Wrong project port");
            c.allowlist = senders;
        }
    }
    check(!c.relay || !c.allowlist.empty(), "An inventoried relay requires dedicated senders");
    std::sort(entries.begin(), entries.end(), [](auto& a, auto& b) { return a.at("project") < b.at("project"); });
    J assignment = {{"projects", entries}, {"pt_senders", opts.pt}, {"chain_id", c.chainId}};
    const auto file = dir / (".dcn-wallets-" + std::to_string(c.chainId) + ".json");
    if (!opts.readOnly)
    {
        if (auto f = std::fopen(file.string().c_str(), "wx"))
        {
            auto s = assignment.dump() + "\n";
            std::fwrite(s.data(), 1, s.size(), f);
            std::fclose(f);
        }
    }
    std::ifstream in(file);
    check(!fs::is_symlink(file) && in && J::parse(in) == assignment, "Wallet assignment mismatch");
}
} // namespace
Database openDB(const std::string& path, bool ro)
{
    sqlite3* ptr = nullptr;
    int flags = ro ? SQLITE_OPEN_READONLY : SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE;
    int rc = sqlite3_open_v2(path.c_str(), &ptr, flags | SQLITE_OPEN_NOFOLLOW | SQLITE_OPEN_FULLMUTEX, nullptr);
    Database db(ptr, &sqlite3_close_v2);
    check(rc == SQLITE_OK, "Unable to open database", 503);
    if (!ro) fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write);
    sql(ptr, "PRAGMA trusted_schema=OFF; PRAGMA foreign_keys=ON; PRAGMA busy_timeout=5000;");
    return db;
}
Settings::Settings(uint64_t chain, unsigned port)
{
    auto& c = base;
    c.chainId = configInt("DCN_CONTRACTS_CHAIN_ID", static_cast<int>(chain), 1);
    check(static_cast<uint64_t>(c.chainId) == chain, "PT and contracts must use the same chain");
    c.project = env("DCN_PROJECT", "local");
    check(std::regex_match(c.project, std::regex("[A-Za-z0-9_-]{1,48}")), "Invalid project");
    c.confirmations = configInt("DCN_CONTRACTS_CONFIRMATIONS", 0, 0, 10000);
    c.startBlock = configInt("DCN_CONTRACTS_INDEX_FROM", 0);
    c.parallelRpc = true;
    const auto addresses = env("DCN_CONTRACTS_TRACE_ADDRESSES");
    if (std::getenv("DCN_CONTRACTS_TRACE_ADDRESSES"))
    {
        const auto list = J::parse(addresses, nullptr, false);
        check(list.is_array() && !list.empty() && list.size() <= 256, "Expected 1 to 256 contract addresses");
        for (const auto& entry : list)
            check(entry.is_string() && c.traceAddresses.insert(address(entry.get<std::string>())).second,
                  "Invalid or duplicate trace address");
        c.traceBatchSize = configInt("DCN_CONTRACTS_TRACE_BATCH", 8, 1, 128);
    }
    readOnly = configInt("DCN_RECOVERY_READ_ONLY", 0, 0, 1);
    mode = readOnly ? "off" : env("DCN_COMPILER", "off");
    check(mode == "off" || mode == "container" || (mode == "local" && chain == 31337), "Invalid compiler");
    interval = readOnly ? 0 : configInt("DCN_CONTRACTS_POLL_MS", 5000, 0, 3600000);
    check(interval == 0 || interval >= 200, "Invalid index interval");
    rpm = configInt("DCN_RPM", 300, 1);
    units = configInt("DCN_UNITS", 3000, 1);
    cacheReadLimit = configInt("DCN_CACHE_READ_LIMIT", cacheReadLimit, 1, 1024);
    cacheQueueMs = configInt("DCN_CACHE_QUEUE_MS", cacheQueueMs, 1, 30000);
    maxLag = configInt("DCN_MAX_LAG", 16);
    c.relay = env("DCN_RELAY", chain == 31337 ? "enabled" : "off") == "enabled";
    check(!readOnly || !c.relay, "Disable relay for recovery");
    check(!std::getenv("DCN_RESTORE_ACK") || (!c.relay && !readOnly),
          "Restore acknowledgement requires a writable primary and disabled relay");
    stopFile = env("DCN_RELAY_FILE");
    const auto rpc = env("DCN_CONTRACTS_RPC"), ref = env("DCN_REFERENCE_RPC");
    const bool inventory = !env("DCN_PROJECTS").empty();
    check(chain == 31337 || (!ref.empty() && inventory && c.confirmations > 0 && !env("DCN_TRACE_PROFILE").empty()),
          "Pinned profile, independent reference, inventory and confirmations required");
    auto dir = fs::absolute(env("DCN_CONTRACTS_DIR", "data"));
    dir = fs::weakly_canonical(dir.parent_path()) / dir.filename();
    if (!readOnly) makeRoot(dir);
    const J scopes = {"read", "compile", "simulate", "follow", "prepare", "send", "confirm", "admin", "monitor"};
    if (inventory)
    {
        selectProject(*this, port, dir);
        dir /= c.project;
        if (!readOnly) makeRoot(dir);
    }
    else
    {
        if (!env("DCN_ACCESS_JSON").empty())
            grants = J::parse(env("DCN_ACCESS_JSON"));
        else
            grants.push_back({{"key", env("DCN_CONTRACTS_API_KEY")}, {"scopes", scopes}});
        std::istringstream senders(env("DCN_EVM_SENDERS"));
        for (std::string s; std::getline(senders, s, ',');)
            c.allowlist.insert(address(s));
    }
    std::set<std::string> keys;
    check(grants.is_array() && !grants.empty() && grants.size() <= 32, "Invalid grants");
    for (auto& group : grants)
    {
        const auto k = group.at("key").get<std::string>();
        if (!group.contains("client"))
        {
            check(!std::getenv("DCN_RPC_ACCOUNTS") || grants.size() == 1, "Stable quota client identifier required");
            group["client"] = "credential-" + std::to_string(keys.size());
        }
        check(std::regex_match(group.at("client").get<std::string>(), std::regex("[A-Za-z0-9._-]{1,128}")),
              "Invalid quota client identifier");
        check(k.size() >= 24 && k.size() <= 256 &&
                  std::ranges::all_of(k, [](unsigned char ch) { return ch >= 33 && ch <= 126; }) &&
                  keys.insert(k).second && group.at("scopes").is_array(),
              "Invalid credential");
        for (auto& scope : group.at("scopes"))
            check(std::ranges::find(scopes, scope) != scopes.end(), "Invalid permission");
    }
    onDemand = configInt("DCN_CONTRACTS_ON_DEMAND", 0, 0, 1);
    demandScopes = configInt("DCN_DEMAND_CACHE_SCOPES", 512, 1, 100000);
    if (std::getenv("DCN_RPC_BUDGET") || std::getenv("DCN_RPC_ACCOUNTS"))
    {
        J config = nullptr, accounts = nullptr;
        if (std::getenv("DCN_RPC_BUDGET"))
        {
            check(!readOnly, "Project RPC budget requires writable storage");
            config = J::parse(env("DCN_RPC_BUDGET"), nullptr, false);
            check(config.is_object(), "Expected an RPC budget");
        }
        if (std::getenv("DCN_RPC_ACCOUNTS"))
        {
            accounts = J::parse(env("DCN_RPC_ACCOUNTS"), nullptr, false);
            check(accounts.is_object() && !ref.empty(), "Expected an RPC account policy with independent reference");
            const auto quotaFile = fs::path(accounts.value("path", ""));
            const auto relative = fs::weakly_canonical(quotaFile).lexically_relative(inventory ? dir.parent_path() : dir);
            check(quotaFile.is_absolute() && !relative.empty() && *relative.begin() == "..",
                  "RPC account ledger must be outside the project data root");
            if (accounts.contains("guard_path"))
            {
                const auto guardFile = fs::path(accounts.at("guard_path").get<std::string>());
                const auto guardRelative =
                    fs::weakly_canonical(guardFile).lexically_relative(inventory ? dir.parent_path() : dir);
                check(guardFile.is_absolute() && !guardRelative.empty() && *guardRelative.begin() == "..",
                      "RPC account guard must be outside the project data root");
            }
            check(J::parse(env("DCN_CONTRACTS_EVENT_FALLBACK_RPCS", "[]")) == J::array(),
                  "Unmetered fallback RPC disabled");
            // Client attribution follows the worker executing a metered operation.
            c.parallelRpc = false;
        }
        rpcBudget = makeRpcBudget((dir / "rpc-budget.sqlite").string(), config, accounts, c.project);
    }
    if (onDemand)
    {
        check((rpcBudget || readOnly) && !c.relay, "On-demand indexing requires RPC budgeting and relay off");
        interval = 0;
    }
    primary = makeProvider(rpc, rpcBudget);
    c.rpc = primary.call;
    c.callCode = primary.callCode;
    if (!ref.empty())
    {
        check(ref != rpc && ref + "/" != rpc && rpc + "/" != ref, "Distinct reference required");
        if (onDemand)
        {
            // Different paths or port spellings on one local listener do not establish independence.
            const auto first = dcn::rpc::parseEndpoint(rpc);
            const auto second = dcn::rpc::parseEndpoint(ref);
            check(first && second && (first->host != second->host || first->port != second->port),
                  "Independent on-demand RPC listeners required");
        }
        control = makeProvider(ref, rpcBudget, true);
        c.reference = control.call;
    }
    if (interval)
    {
        indexPrimary = makeProvider(rpc, rpcBudget);
        if (c.reference) indexControl = makeProvider(ref, rpcBudget, true);
    }
    if (!env("DCN_TRACE_PROFILE").empty()) profile = J::parse(env("DCN_TRACE_PROFILE"));
    check(!onDemand || profile.is_object(), "On-demand mode requires a pinned profile");
    c.genesisHash = profile.is_null() ? header(c.rpc, 0).at("hash").get<std::string>() : lower(profile.at("genesis"));
    c.receiptsOnly = profile.is_object() && profile.value("format", "") == "receipts-v1";
    check(!onDemand || c.receiptsOnly, "On-demand mode requires receipts-v1");
    if (!onDemand) verifyChain(c);
    if (c.receiptsOnly)
    {
        fields(profile, {"format", "genesis", "probe_height"});
        if (profile.contains("probe_height"))
            check(profile.at("probe_height").is_number_integer() && profile.at("probe_height") >= 0 &&
                      profile.at("probe_height") <= 9007199254740991ULL,
                  "Invalid receipt probe height");
        check(c.genesisHash.size() == 66 && c.genesisHash.starts_with("0x") &&
                  c.genesisHash.find_first_not_of("0123456789abcdef", 2) == std::string::npos,
              "Invalid receipts genesis");
        check(!c.relay && c.traceAddresses.empty(), "Receipts profile requires disabled relay and no trace selection");
    }
    else
    {
        c.profileEnabled = probe(c, profile).at("analysis");
        check(c.profileEnabled, "Execution profile could not be verified");
    }
    dbPath = (dir / "contracts.sqlite").string();
    eventsEnabled = configInt("DCN_CONTRACTS_EVENTS", 0, 0, 1);
    if (eventsEnabled)
    {
        eventPath = (dir / "contract-events.sqlite").string();
        eventInterval = (readOnly || onDemand) ? 0 : configInt("DCN_CONTRACTS_EVENT_POLL_MS", 2000, 0, 3600000);
        check(!eventInterval || eventInterval >= 200, "Event poll interval must be zero or at least 200 ms");
        eventRetention = configInt("DCN_CONTRACTS_EVENT_KEEP_BLOCKS", 7200);
        const auto first = env("DCN_CONTRACTS_EVENT_FROM", env("DCN_CONTRACTS_INDEX_FROM", "recent"));
        eventStart = first == "recent" ? -1 : configInt("DCN_CONTRACTS_EVENT_FROM", static_cast<int>(c.startBlock));
        eventBatch = configInt("DCN_CONTRACTS_EVENT_BATCH", 8, 1, 128);
        if (!readOnly)
        {
            eventCooldownMs = configInt("DCN_CONTRACTS_EVENT_COOLDOWN_MS", 30000, 200, 300000);
            eventStandbys = eventSpares(rpc, ref, J::parse(env("DCN_CONTRACTS_EVENT_FALLBACK_RPCS", "[]"),
                                                        nullptr, false), rpcBudget);
        }
    }
    auto journal = fs::path(env("DCN_JOURNAL_DIR", (dir / "journal").string()));
    journal = fs::weakly_canonical(journal.parent_path()) / journal.filename();
    journalPath = (journal / (".dcn-" + c.project + "-" + std::to_string(chain) + ".sqlite")).string();
    if (readOnly) return;
    makeRoot(journal);
    auto lease = [&](const std::string& p)
    {
        auto handle = openDB(p + ".writer.sqlite");
        sql(handle.get(), "PRAGMA busy_timeout=0; BEGIN EXCLUSIVE");
        leases.push_back(std::move(handle));
    };
    lease(dbPath);
    lease(journalPath);
    if (!c.allowlist.empty() || !pt.empty())
    {
        const auto root = native::walletLeaseDirectory();
        for (auto& list : {pt, c.allowlist})
            for (auto& sender : list)
                lease((root / (std::to_string(chain) + "-" + sender)).string());
    }
    if (!env("DCN_METADATA_DB").empty())
    {
        auto db = openDB(env("DCN_METADATA_DB"), true);
        c.metadataDb = db.get();
        check(!row(c.metadataDb, "SELECT 1 FROM metadata_scope WHERE project=? AND chain_id=?", {c.project, c.chainId})
                   .is_null(),
              "Wrong metadata project");
        leases.push_back(std::move(db));
    }
}
bool Settings::relayAllowed() const
{
    if (!base.relay || readOnly) return false;
    if (stopFile.empty()) return true;
    std::string value, extra;
    std::ifstream f(stopFile);
    return (f >> value) && value == "enabled" && !(f >> extra);
}
Connection::Connection(const Settings& s, bool startup) : ctx(s.base), db(openDB(s.dbPath, s.readOnly))
{
    ctx.db = db.get();
    if (startup && !s.readOnly)
    {
        sql(ctx.db,
            "PRAGMA journal_mode=WAL; CREATE TABLE IF NOT EXISTS evm_project(id INTEGER PRIMARY KEY "
            "CHECK(id=1),project TEXT,chain INTEGER)");
        sql(ctx.db, "INSERT OR IGNORE INTO evm_project VALUES(1,?,?)", {ctx.project, ctx.chainId});
    }
    if (startup)
    {
        auto owner = row(ctx.db, "SELECT * FROM evm_project");
        check(owner.at("project") == ctx.project && owner.at("chain") == ctx.chainId, "Wrong project or chain");
        if (s.readOnly)
        {
            verifyHistoryPolicy(ctx);
            auto cfg = row(ctx.db, "SELECT * FROM evm_history_config WHERE chain_id=?", {ctx.chainId});
            check(cfg.at("genesis") == ctx.genesisHash &&
                      row(ctx.db, "PRAGMA integrity_check").at("integrity_check") == "ok" &&
                      row(ctx.db, "PRAGMA foreign_key_check").is_null(),
                  "Invalid snapshot");
        }
        else
        {
            initTransactions(ctx);
            initGraph(ctx);
            initHistory(ctx);
            initLiveCalls(ctx);
            initDemand(ctx);
        }
    }
    if (s.readOnly)
    {
        ctx.relay = false;
        sql(ctx.db, "PRAGMA query_only=ON");
    }
    else
    {
        attachRecovery(ctx, s.journalPath, startup);
        if (!startup) return;
        const auto* approval = std::getenv("DCN_RESTORE_ACK");
        const bool held = !row(ctx.db, "SELECT 1 FROM evm_lineage WHERE hold IS NOT NULL").is_null();
        if (!s.onDemand && (!s.interval || (held && (s.base.relay || approval))))
        {
            const auto head = syncLedger(ctx);
            syncGraph(ctx, head);
        }
        if (held && approval && !s.base.relay)
            reconcileRestore(ctx, s.pt, J::parse(approval, nullptr, false), s.onDemand);
    }
}
} // namespace dcn::contracts
