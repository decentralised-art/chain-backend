#include "tx_recovery.hpp"

#include "crypto.hpp"
#include "graph.hpp"
#include "history.hpp"
#include "private_sqlite.hpp"
#include "tx_internal.hpp"

#include <filesystem>

namespace dcn::contracts
{
namespace
{
using std::string;

constexpr const char* tables[] = {"evm_intents",        "evm_compilations",
                                  "evm_request_keys",   "evm_attempts",
                                  "evm_replacements",   "evm_outcomes",
                                  "evm_anchors",        "evm_recovery",
                                  "evm_provenance",     "evm_orphaned_deployments",
                                  "evm_contracts",      "evm_dependency_watches",
                                  "evm_disabled_roles", "evm_dependency_edges",
                                  "evm_role_periods",   "evm_archived_edges",
                                  "evm_rule_audit",     "evm_graph_tip",
                                  "evm_graph_prefix",   "evm_anchor_revision"};

void require(bool ok, const string& msg)
{
    if (!ok) fail(503, msg, "recovery_blocked");
}

string newId()
{
    auto bytes = crypto::randomBytes(16);
    bytes[6] = static_cast<char>((bytes[6] & 15) | 0x40);
    bytes[8] = static_cast<char>((bytes[8] & 63) | 0x80);
    auto h = tx::hex(bytes);
    return h.substr(0, 8) + "-" + h.substr(8, 4) + "-" + h.substr(12, 4) + "-" + h.substr(16, 4) + "-" + h.substr(20);
}

J lineage(sqlite3* db, const string& table)
{
    auto ids = rows(db, "SELECT * FROM " + table + " LIMIT 2");
    if (ids.empty()) return nullptr;
    auto& id = ids.at(0);
    require(ids.size() == 1 && id.at("seq").is_number_integer() && id.at("seq") >= 0 &&
                id.at("seq") <= 9007199254740991ULL && id.at("uuid").is_string(),
            "Invalid recovery lineage");
    const auto& uuid = id.at("uuid").get_ref<const string&>();
    require(uuid.size() == 36 && uuid.find_first_not_of("0123456789abcdef-") == string::npos,
            "Invalid journal identifier");
    return id;
}

struct Replica
{
    string name, dest, columns, keys, match, newValues, assignments;
    Replica(sqlite3* db, const string& source, bool fresh) : name(source), dest("safe_" + source)
    {
        auto layout = rows(db, "PRAGMA main.table_info(" + name + ")");
        require(!layout.empty(), "Missing recovery table");
        bool noKey = std::ranges::none_of(layout, [](const J& item) { return item.at("pk") != 0; });
        if (noKey) layout.insert(layout.begin(), J {{"name", "rowid"}, {"pk", 1}});
        for (const auto& column : layout)
        {
            string field = column.at("name");
            require(!field.empty() &&
                        field.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") ==
                            string::npos,
                    "Invalid recovery column");
            if (!columns.empty())
            {
                columns += ",";
                newValues += ",";
                assignments += ",";
            }
            columns += field;
            newValues += "NEW." + field;
            assignments += field + "=excluded." + field;
            if (column.at("pk") != 0)
            {
                if (!keys.empty())
                {
                    keys += ",";
                    match += " AND ";
                }
                keys += field;
                match += field + "=OLD." + field;
            }
        }
        if (fresh)
        {
            sql(db,
                "CREATE TABLE guard." + dest + "(" + columns + ", PRIMARY KEY(" + keys +
                    "));"
                    "INSERT INTO guard." +
                    dest + " SELECT " + columns + " FROM main." + name);
        }
        // Unqualified names inside TEMP triggers resolve to main first.
        require(row(db, "SELECT name FROM main.sqlite_master WHERE lower(name) IN (?, 'safe_state')", {dest}).is_null(),
                "Recovery destination shadowed");
        auto safe = rows(db, "PRAGMA guard.table_info(" + dest + ")");
        require(safe.size() == layout.size(), "Recovery layout mismatch");
        for (size_t i = 0; i < layout.size(); ++i)
            require(safe.at(i).at("name") == layout.at(i).at("name") &&
                        (safe.at(i).at("pk") != 0) == (layout.at(i).at("pk") != 0),
                    "Recovery field mismatch");
    }

    void restore(sqlite3* db) const
    {
        if (name == "evm_anchor_revision" || name == "evm_graph_prefix") sql(db, "DELETE FROM main." + name);
        sql(db, "INSERT INTO main." + name + "(" + columns + ") SELECT " + columns + " FROM guard." + dest);
    }

    void install(sqlite3* db) const
    {
        for (string op : {"INSERT", "UPDATE", "DELETE"})
        {
            string body;
            if (op != "INSERT") body += "DELETE FROM " + dest + " WHERE " + match + ";";
            if (op != "DELETE")
                body += "INSERT INTO " + dest + " VALUES(" + newValues +
                        ") "
                        "ON CONFLICT DO UPDATE SET " +
                        assignments + ";";
            sql(db,
                "CREATE TEMP TRIGGER mirror_" + name + "_" + op + " AFTER " + op + " ON main." + name + " BEGIN " +
                    body + "UPDATE safe_state SET seq=seq+1; UPDATE evm_lineage SET seq=seq+1; END");
        }
    }
};

bool acceptable(const J& record)
{
    auto& state = record.at("state");
    return state == "mined" || state == "reverted" || state == "replaced";
}

bool acknowledges(const Context& c, const J& ack, const J& owner)
{
    if (!ack.is_object() || !ack.contains("nonces") || !ack.at("nonces").is_object() ||
        !ack.contains("chain_id") || !ack.at("chain_id").is_number_integer() ||
        !owner.at("hold").is_string() || owner.at("hold").get_ref<const string&>().empty())
        return false;
    J expected = {{"hold", owner.at("hold")},
                  {"uuid", owner.at("uuid")},
                  {"project", c.project},
                  {"chain_id", c.chainId},
                  {"pt_reconciled", true},
                  {"mcp_reconciled", true}};
    for (const auto& [key, value] : expected.items())
        if (!ack.contains(key) || ack.at(key) != value) return false;
    return true;
}

bool portableRestore(Context& c, const J& records, const J& start)
{
    if (c.allowlist.empty() || !c.reference) return false;
    for (const auto& record : records)
        if (!c.allowlist.contains(record.at("sender").get<string>())) return false;
    J index = historyStatus(c);
    J watches = graphStatus(c);
    if (!index.at("complete").get<bool>() || watches.at("failed") != 0 || watches.at("anchor").is_null() ||
        index.at("tip") != watches.at("anchor").at("number") ||
        index.at("block_hash") != watches.at("anchor").at("hash") || index.at("tip") != start.at("number") ||
        index.at("block_hash") != start.at("hash"))
        return false;
    return row(c.db,
               R"SQL(
        SELECT 1 FROM evm_anchors a JOIN evm_intents i USING(id) JOIN evm_outcomes o USING(id)
        LEFT JOIN evm_executions t ON t.chain_id=a.chain_id AND t.height=a.block_number AND t.tx_hash=i.tx_hash
        LEFT JOIN evm_history_blocks b ON b.chain_id=a.chain_id AND b.height=a.block_number
        WHERE a.chain_id=? AND o.state IN ('mined','reverted')
        AND (t.tx_hash IS NULL OR t.success<>(o.state='mined') OR b.hash IS NOT a.block_hash)
        LIMIT 1
    )SQL",
               {c.chainId})
        .is_null();
}

bool cacheOnlyRestore(Context& c)
{
    // A receipts-v1 cache cannot prove execution coverage or reconcile a sender.
    // Only an empty writer journal can be acknowledged without contacting the chain.
    if (!c.receiptsOnly || c.genesisHash.empty()) return false;
    verifyHistoryPolicy(c);
    for (const string name : tables)
    {
        const string condition = name == "evm_anchor_revision" ? " WHERE revision<>0 OR verified<>0" : "";
        for (const string prefix : {"main.", "guard.safe_"})
            if (!row(c.db, "SELECT 1 FROM " + prefix + name + condition + " LIMIT 1").is_null()) return false;
    }
    return true;
}

void advanceGuard(sqlite3* db, const J& safe)
{
    require(safe.at("seq") < 9007199254740991LL, "Journal sequence exhausted");
    sql(db, "UPDATE guard.safe_state SET seq=seq+1 WHERE uuid=? AND seq=?", {safe.at("uuid"), safe.at("seq")});
    require(sqlite3_changes(db) == 1, "Could not record restore decision");
}

void releaseHold(Context& c, const J& owner)
{
    // Advance both sequences on consumption. Restoring even an unmarked copy from
    // before acknowledgement will now issue a new challenge from the newer mirror.
    atomic(c.db,
           [&]
           {
               const auto safe = lineage(c.db, "guard.safe_state");
               require(!safe.is_null() && safe.at("project") == c.project && safe.at("chain") == c.chainId &&
                           safe.at("genesis") == c.genesisHash && safe.at("uuid") == owner.at("uuid") &&
                           safe.at("seq") == owner.at("seq"),
                       "Independent journal changed during reconciliation");
               sql(c.db, "UPDATE main.evm_lineage SET hold=NULL,seq=seq+1 WHERE uuid=? AND hold=? AND seq=?",
                   {owner.at("uuid"), owner.at("hold"), owner.at("seq")});
               require(sqlite3_changes(c.db) == 1, "Restore challenge changed during reconciliation");
               advanceGuard(c.db, safe);
           });
}
} // namespace

void attachRecovery(Context& c, const string& journalPath, bool startup)
{
    auto db = c.db;
    const auto* path = sqlite3_db_filename(db, "main");
    if (!path || !*path) return;
    require(!journalPath.empty() && journalPath.find('\0') == string::npos && !c.project.empty() &&
                c.project.size() <= 48 &&
                c.project.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") ==
                    string::npos,
            "Invalid recovery settings");
    sql(db, "PRAGMA main.synchronous=FULL; PRAGMA recursive_triggers=ON; PRAGMA trusted_schema=OFF;");
    if (startup)
        sql(db,
            "CREATE TABLE IF NOT EXISTS evm_lineage(uuid TEXT PRIMARY KEY,seq INTEGER,hold TEXT);"
            "CREATE TABLE IF NOT EXISTS evm_restore(id INTEGER PRIMARY KEY CHECK(id=1));");
    auto prior = lineage(db, "main.evm_lineage");
    bool fresh = prior.is_null();
    bool restore = !row(db, "SELECT 1 FROM main.evm_restore").is_null();
    require(startup || (!fresh && !restore), "Startup reconciliation required");
    require(!fresh || !restore, "Cannot reconcile restore without journal identifier");
    auto file = std::filesystem::absolute(journalPath);
    native::privateSQLiteFile(file, fresh);
    sql(db, "ATTACH DATABASE ? AS guard", {file.string()});
    native::privateSQLiteFile(file, false);
    sql(db, "PRAGMA guard.synchronous=FULL;");
    if (startup) sql(db, "PRAGMA guard.journal_mode=DELETE;");
    auto initialize = [&]
    {
        if (startup) sql(db, "PRAGMA defer_foreign_keys=ON");
        if (fresh)
        {
            auto uuid = newId();
            sql(db,
                "CREATE TABLE guard.safe_state(uuid TEXT PRIMARY KEY,seq INTEGER,project TEXT,chain INTEGER,genesis "
                "TEXT)");
            sql(db, "INSERT INTO guard.safe_state VALUES(?,0,?,?,?)", {uuid, c.project, c.chainId, c.genesisHash});
            sql(db, "INSERT INTO main.evm_lineage VALUES(?,0,NULL)", {uuid});
        }
        auto current = lineage(db, "main.evm_lineage");
        auto safe = lineage(db, "guard.safe_state");
        require(!current.is_null() && !safe.is_null() && current.at("uuid") == safe.at("uuid") &&
                    safe.at("project").get<string>() == c.project && safe.at("chain") == c.chainId &&
                    safe.at("genesis").get<string>() == c.genesisHash && safe.at("seq") >= current.at("seq"),
                "Independent journal is stale or belongs to another deployment");
        std::vector<Replica> copies;
        for (auto name : tables)
            copies.emplace_back(db, name, fresh);
        if (!fresh && (safe.at("seq") != current.at("seq") || restore))
        {
            require(startup, "Journal changed. Startup reconciliation required");
            require(row(db, "PRAGMA guard.integrity_check").at("integrity_check") == "ok", "Invalid recovery journal");
            for (auto it = copies.rbegin(); it != copies.rend(); ++it)
                sql(db, "DELETE FROM main." + it->name);
            for (const auto& replica : copies)
                replica.restore(db);
            // Mirror triggers are installed only after restoring the rows. Record the
            // challenge itself so that a pre-hold primary cannot silently undo it.
            sql(db, "UPDATE main.evm_lineage SET seq=?+1,hold=?", {safe.at("seq"), newId()});
            require(sqlite3_changes(db) == 1, "Could not record restore challenge");
            advanceGuard(db, safe);
            require(row(db, "PRAGMA main.foreign_key_check").is_null(), "Inconsistent restored state");
        }
        if (restore) sql(db, "DELETE FROM main.evm_restore");
        for (const auto& replica : copies)
            replica.install(db);
        if (!lineage(db, "main.evm_lineage").at("hold").is_null()) c.relay = false;
    };
    if (startup)
        atomic(db, initialize);
    else
    {
        // Installing TEMP triggers changes no shared rows. A read snapshot
        // avoids reserving both databases for the lifetime of unrelated reads.
        sql(db, "BEGIN");
        try
        {
            initialize();
            sql(db, "COMMIT");
        }
        catch (...)
        {
            sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
            throw;
        }
    }
}

void reconcileRestore(Context& c, const std::set<string>& pt, const J& ack, bool onDemand)
{
    auto owner = lineage(c.db, "main.evm_lineage");
    if (owner.is_null() || owner.at("hold").is_null()) return;
    const bool enabled = c.relay;
    c.relay = false;
    if (enabled || !acknowledges(c, ack, owner)) return;
    const auto& nonces = ack.at("nonces");
    if (onDemand)
    {
        if (pt.empty() && c.allowlist.empty() && nonces.empty() && cacheOnlyRestore(c)) releaseHold(c, owner);
        return;
    }
    if (!row(c.db, "SELECT 1 FROM evm_recovery LIMIT 1").is_null()) return;
    auto wallets = c.allowlist;
    for (const auto& raw : pt)
        if (!wallets.insert(address(raw)).second) return;
    auto records = rows(c.db,
                        R"SQL(
        SELECT json_extract(i.payload,'$.transaction.from') sender,
               json_extract(i.payload,'$.transaction.nonce') nonce, i.tx_hash, o.state FROM evm_intents i
        LEFT JOIN evm_outcomes o USING(id) WHERE i.chain_id=?
    )SQL",
                        {c.chainId});
    for (const auto& record : records)
    {
        if (!record.at("tx_hash").is_null() && !acceptable(record) && record.at("state") != "prepared") return;
        wallets.insert(address(record.at("sender")));
    }
    if (nonces.size() != wallets.size()) return;
    const auto height = tx::verifyChain(c, true);
    auto start = header(c.rpc, height);
    if (c.reference && header(c.reference, height).at("hash") != start.at("hash")) return;
    if (c.chainId != 31337 && !portableRestore(c, records, start)) return;
    assertCatalogue(c);
    for (const auto& wallet : wallets)
    {
        const auto latest = number(c.rpc("eth_getTransactionCount", {wallet, "latest"}));
        if (number(c.rpc("eth_getTransactionCount", {wallet, "pending"})) != latest) return;
        if (!nonces.contains(wallet) || !nonces.at(wallet).is_number_integer() || nonces.at(wallet) != latest) return;
        if (c.reference && (number(c.reference("eth_getTransactionCount", {wallet, "latest"})) != latest ||
                            number(c.reference("eth_getTransactionCount", {wallet, "pending"})) != latest))
            return;
        for (const auto& record : records)
            if (record.at("sender").get<string>() == wallet && acceptable(record) && record.at("nonce") >= latest)
                return;
    }
    if (tx::verifyChain(c, true) != height || header(c.rpc, height).at("hash") != start.at("hash") ||
        (c.reference && header(c.reference, height).at("hash") != start.at("hash")))
        return;
    releaseHold(c, owner);
}
} // namespace dcn::contracts
