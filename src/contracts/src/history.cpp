#include "history_internal.hpp"
#include "demand.hpp"
#include "sqlite/statement.hpp"

#include <algorithm>
#include <chrono>
#include <utility>
#include <vector>

namespace dcn::contracts
{
namespace execution
{
namespace
{
constexpr auto schema = R"SQL(
CREATE TABLE IF NOT EXISTS evm_history_config (
  chain_id INTEGER PRIMARY KEY, genesis TEXT NOT NULL, first INTEGER NOT NULL,
  failed_block INTEGER, error TEXT
);
CREATE TABLE IF NOT EXISTS evm_history_blocks (
  chain_id INTEGER NOT NULL, height INTEGER NOT NULL, hash TEXT NOT NULL, parent TEXT NOT NULL,
  tx_count INTEGER NOT NULL, timestamp INTEGER NOT NULL, PRIMARY KEY(chain_id,height)
);
CREATE TABLE IF NOT EXISTS evm_executions (
  chain_id INTEGER NOT NULL, height INTEGER NOT NULL, tx_index INTEGER NOT NULL,
  tx_hash TEXT NOT NULL, success INTEGER NOT NULL,
  data TEXT NOT NULL, value TEXT NOT NULL, return_data TEXT NOT NULL, gas_used TEXT NOT NULL,
  PRIMARY KEY(chain_id,height,tx_index), UNIQUE(chain_id,tx_hash),
  FOREIGN KEY(chain_id,height) REFERENCES evm_history_blocks(chain_id,height) ON DELETE CASCADE
);
CREATE TABLE IF NOT EXISTS evm_receipt_roots (
  chain_id INTEGER NOT NULL,height INTEGER NOT NULL,tx_index INTEGER NOT NULL,
  sender TEXT NOT NULL, target TEXT, creation TEXT,
  PRIMARY KEY(chain_id,height,tx_index),
  FOREIGN KEY(chain_id,height,tx_index) REFERENCES evm_executions(chain_id,height,tx_index) ON DELETE CASCADE
) WITHOUT ROWID;
CREATE TABLE IF NOT EXISTS evm_trace_policy (
  chain_id INTEGER PRIMARY KEY, addresses TEXT NOT NULL, retry_after INTEGER NOT NULL DEFAULT 0
);
CREATE TABLE IF NOT EXISTS evm_trace_selection (
  chain_id INTEGER NOT NULL, height INTEGER NOT NULL, tx_index INTEGER NOT NULL,
  sender TEXT NOT NULL, target TEXT, creation TEXT,
  state TEXT NOT NULL CHECK(state IN ('pending','verified','failed')),
  attempts INTEGER NOT NULL DEFAULT 0, error TEXT, next_retry INTEGER NOT NULL,
  PRIMARY KEY(chain_id,height,tx_index),
  FOREIGN KEY(chain_id,height,tx_index) REFERENCES evm_executions(chain_id,height,tx_index) ON DELETE CASCADE
) WITHOUT ROWID;
CREATE INDEX IF NOT EXISTS evm_trace_work ON evm_trace_selection(chain_id,next_retry,height,tx_index)
    WHERE state!='verified';
CREATE INDEX IF NOT EXISTS evm_trace_totals ON evm_trace_selection(chain_id,state,height);
CREATE TABLE IF NOT EXISTS evm_observations (
  chain_id INTEGER NOT NULL, height INTEGER NOT NULL, tx_index INTEGER NOT NULL,
  step INTEGER NOT NULL, ordinal INTEGER NOT NULL, kind TEXT NOT NULL,
  sender TEXT, target TEXT, body TEXT NOT NULL,
  PRIMARY KEY(chain_id,height,tx_index,step,ordinal),
  FOREIGN KEY(chain_id,height,tx_index) REFERENCES evm_executions(chain_id,height,tx_index) ON DELETE CASCADE
);
CREATE INDEX IF NOT EXISTS evm_history_to ON evm_observations(chain_id,target,height,tx_index,step,ordinal,kind);
CREATE INDEX IF NOT EXISTS evm_history_from ON evm_observations(chain_id,sender,height,tx_index,step,ordinal,kind);
CREATE TABLE IF NOT EXISTS evm_history_progress (
  chain_id INTEGER PRIMARY KEY,
  revision INTEGER NOT NULL,
  transactions INTEGER NOT NULL,
  receipt_count INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS evm_history_evidence (
  chain_id INTEGER PRIMARY KEY,
  profile INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS evm_invocations (
  chain_id INTEGER NOT NULL,height INTEGER NOT NULL,tx_index INTEGER NOT NULL,step INTEGER NOT NULL,
  target TEXT NOT NULL, selector TEXT,
  PRIMARY KEY(chain_id,height,tx_index,step),
  FOREIGN KEY(chain_id,height,tx_index) REFERENCES evm_executions(chain_id,height,tx_index) ON DELETE CASCADE
);
CREATE INDEX IF NOT EXISTS evm_invocation_target ON evm_invocations(chain_id,target,height,tx_index,step);
CREATE INDEX IF NOT EXISTS evm_invocation_selector ON evm_invocations(chain_id,selector,target,height,tx_index,step);
CREATE TABLE IF NOT EXISTS evm_history_gaps (
  chain_id INTEGER NOT NULL, height INTEGER NOT NULL,
  error TEXT NOT NULL, attempts INTEGER NOT NULL, category TEXT NOT NULL, receipts INTEGER NOT NULL,
  next_retry INTEGER NOT NULL, first_seen INTEGER NOT NULL,
  PRIMARY KEY(chain_id,height),
  FOREIGN KEY(chain_id,height) REFERENCES evm_history_blocks(chain_id,height) ON DELETE CASCADE
);
CREATE INDEX IF NOT EXISTS evm_retry_schedule ON evm_history_gaps(chain_id,next_retry,height);
CREATE TABLE IF NOT EXISTS evm_created (
  chain_id INTEGER NOT NULL,height INTEGER NOT NULL,tx_index INTEGER NOT NULL,step INTEGER NOT NULL,
  target TEXT NOT NULL, sender TEXT NOT NULL, selector TEXT, body TEXT NOT NULL,
  PRIMARY KEY(chain_id,height,tx_index,step),
  FOREIGN KEY(chain_id,height,tx_index) REFERENCES evm_executions(chain_id,height,tx_index) ON DELETE CASCADE
);
CREATE INDEX IF NOT EXISTS evm_created_target ON evm_created(chain_id,target,height,tx_index,step);
CREATE INDEX IF NOT EXISTS evm_created_sender ON evm_created(chain_id,sender,height,tx_index,step);
CREATE INDEX IF NOT EXISTS evm_created_selector ON evm_created(chain_id,selector,height,tx_index,step);
)SQL";

int64_t nowMs()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

J counts(Context& c, int64_t last)
{
    if (c.receiptsOnly)
        return row(c.db,
                   "SELECT 0 transactions, coalesce(sum(tx_count),0) receipt_count FROM evm_history_blocks "
                   "WHERE chain_id=? AND height<=?",
                   {c.chainId, last});
    if (!c.traceAddresses.empty())
        return row(c.db,
                   R"SQL(
            SELECT (SELECT count(*) FROM evm_trace_selection
                    WHERE chain_id=? AND height<=? AND state='verified') AS transactions,
                   coalesce(sum(tx_count),0) AS receipt_count
            FROM evm_history_blocks WHERE chain_id=? AND height<=?
        )SQL",
                   {c.chainId, last, c.chainId, last});
    return row(c.db,
               R"SQL(
        SELECT COALESCE(SUM(CASE WHEN g.height IS NULL THEN b.tx_count ELSE 0 END),0) transactions,
          COALESCE(SUM(b.tx_count),0) receipt_count FROM evm_history_blocks b
        LEFT JOIN evm_history_gaps g USING(chain_id,height) WHERE b.chain_id=? AND b.height<=?
    )SQL",
               {c.chainId, last});
}

void recount(Context& c)
{
    auto totals = counts(c, safeInteger);
    sql(c.db,
        "UPDATE evm_history_progress SET transactions=?,receipt_count=?,revision=revision+1 WHERE chain_id=?",
        {totals.at("transactions"), totals.at("receipt_count"), c.chainId});
}

// Profiles 3 and 4 deliberately cannot be opened as an exhaustive history.
int profile(const Context& c)
{
    return (c.reference ? 2 : 1) + (c.receiptsOnly ? 4 : c.traceAddresses.empty() ? 0 : 2);
}

void checkPolicy(Context& c)
{
    auto policy = row(c.db, "SELECT profile FROM evm_history_evidence WHERE chain_id=?", {c.chainId});
    if (policy.is_null() || policy.at("profile") != profile(c)) fail(409, "History profile mismatch", "index_profile");
    if (c.traceAddresses.empty()) return;
    auto scope = row(c.db, "SELECT addresses FROM evm_trace_policy WHERE chain_id=?", {c.chainId});
    if (scope.is_null() || scope.at("addresses") != J(c.traceAddresses).dump())
        fail(409, "Trace address set differs. Use a separate history database", "index_profile");
}

void setup(Context& c)
{
    const auto id = c.chainId;
    auto* db = c.db;
    check(c.startBlock >= 0 && c.startBlock <= safeInteger, "Invalid first block");
    sql(db, "PRAGMA foreign_keys=ON; PRAGMA busy_timeout=5000");
    atomic(db,
           [&]
           {
               sql(db, schema);
               if (row(db, "SELECT 1 FROM pragma_table_info('evm_history_gaps') WHERE name='first_seen'").is_null())
               {
                   sql(db, "ALTER TABLE evm_history_gaps ADD COLUMN first_seen INTEGER NOT NULL DEFAULT 0");
                   sql(db, "UPDATE evm_history_gaps SET first_seen=?", {nowMs()});
               }
               if (!c.genesisHash.empty())
                   sql(db,
                       "INSERT OR IGNORE INTO evm_history_config(chain_id,genesis,first) VALUES(?,?,?)",
                       {id, c.genesisHash, c.startBlock});
               auto state = row(db, "SELECT genesis,first FROM evm_history_config WHERE chain_id=?", {id});
               if (!state.is_null() && (state.at("first") != c.startBlock ||
                                        (!c.genesisHash.empty() && state.at("genesis") != J(c.genesisHash))))
                   fail(409, "Choose a distinct database for another genesis or starting block", "index_identity");

               sql(db, "INSERT OR IGNORE INTO evm_history_progress VALUES (?,1,0,0)", {id});
               const bool fresh = sqlite3_changes(db) != 0;
               auto policy = row(db, "SELECT profile FROM evm_history_evidence WHERE chain_id=?", {id});
               const int before = policy.is_null() ? 0 : policy.at("profile").get<int>();
               if (c.receiptsOnly)
               {
                   if (before == profile(c)) return;
                   if (!fresh || !policy.is_null())
                       fail(409, "Choose a separate database for receipt-only history", "index_profile");
                   sql(db, "INSERT INTO evm_history_evidence VALUES (?,?)", {id, profile(c)});
                   return;
               }
               if (!c.traceAddresses.empty())
               {
                   if (before == profile(c))
                   {
                       checkPolicy(c);
                       return;
                   }
                   if (before > 2 ||
                       !row(db, "SELECT 1 FROM evm_history_blocks WHERE chain_id=? LIMIT 1", {id}).is_null())
                       fail(409, "Choose a separate database for another trace policy", "index_profile");
                   sql(db,
                       "INSERT INTO evm_trace_policy(chain_id,addresses) VALUES(?,?)",
                       {id, J(c.traceAddresses).dump()});
                   sql(db, "INSERT OR REPLACE INTO evm_history_evidence VALUES (?,?)", {id, profile(c)});
                   recount(c);
                   return;
               }
               if (!policy.is_null() && before != 1 && before != 2)
                   fail(409, "Unknown history evidence version", "index_profile");
               if (!fresh && before == profile(c)) return;
               sql(db, "INSERT OR REPLACE INTO evm_history_evidence VALUES (?,?)", {id, profile(c)});
               if (fresh || before != 2 || profile(c) != 1)
               {
                   // Comparing two providers requires replaying every populated block
                   // that lacks that evidence. Complete receipt sets remain available.
                   for (const auto* table : {"evm_created", "evm_invocations", "evm_observations"})
                       sql(db, std::string("DELETE FROM ") + table + " WHERE chain_id=?", {id});
                   sql(db,
                       R"SQL(
                INSERT OR IGNORE INTO evm_history_gaps
                SELECT chain_id,height,'legacy_retrace',0,'evidence',1,0,? FROM evm_history_blocks
                WHERE chain_id=? AND tx_count>0
            )SQL",
                       {nowMs(), id});
               }
               recount(c);
           });
}

J progress(Context& c)
{
    auto r = row(c.db,
                 R"SQL(
        SELECT p.revision,p.transactions,p.receipt_count,e.profile,
               (SELECT max(height) FROM evm_history_blocks WHERE chain_id=p.chain_id) latest
        FROM evm_history_progress p JOIN evm_history_evidence e USING(chain_id) WHERE p.chain_id=?
    )SQL",
                 {c.chainId});
    if (r.is_null() || r.at("profile") != profile(c))
        fail(409, "Trace policy changed. Reopen this index.", "index_profile");
    return r;
}

struct View
{
    int64_t head = 0, last = -1, revision = 0;
    std::string source = "current";
    J genesis, anchor;
};

View view(Context& c)
{
    View v;
    const auto head = tip(c);
    v.head = head.at("number").get<int64_t>();
    v.last = c.startBlock - 1;
    v.genesis = c.genesisHash.empty() ? (v.head == 0 ? head : header(c.rpc, 0)).at("hash") : J(c.genesisHash);
    const auto state = row(c.db, "SELECT genesis,first FROM evm_history_config WHERE chain_id=?", {c.chainId});
    if (!state.is_null() && (state.at("genesis") != v.genesis || state.at("first") != c.startBlock))
        fail(409, "Choose a distinct database for another genesis or starting block", "index_identity");
    const auto p = progress(c);
    v.revision = p.at("revision").get<int64_t>();
    if (p.at("latest").is_null()) return v;
    const auto latest = p.at("latest").get<int64_t>();
    auto high = std::min(v.head, latest);
    if (high < latest) v.source = "provider_behind";
    if (high < c.startBlock) return v;
    v.anchor = high == v.head ? head : header(c.rpc, high);
    if (stored(c, high) == v.anchor.at("hash"))
    {
        v.last = high;
        return v;
    }
    v.source = "reorg_pending";
    while (high > v.last + 1)
    {
        const auto mid = v.last + (high - v.last) / 2;
        if (stored(c, mid) == header(c.rpc, mid).at("hash"))
            v.last = mid;
        else
            high = mid;
    }
    return v;
}

J coverage(Context& c, const View& v, const J& p)
{
    const auto last = v.last;
    const auto first = c.startBlock;
    const auto id = c.chainId;
    const bool stale = v.source != "current";
    const auto state = row(c.db, "SELECT failed_block,error FROM evm_history_config WHERE chain_id=?", {id});
    const bool failed = !state.is_null() && !state.at("failed_block").is_null() && state.at("failed_block") <= v.head &&
                        state.at("failed_block") > last;
    auto gaps = rows(c.db,
                     R"SQL(
        SELECT height AS block_number,error,attempts,category,receipts FROM evm_history_gaps
        WHERE chain_id=? AND height<=? ORDER BY height LIMIT 64
    )SQL",
                     {id, last});
    int64_t through = last, receiptHeight = last;
    J oldest = nullptr, failedBlock = nullptr, error = nullptr;
    auto gapCount = gaps.size();
    if (!gaps.empty())
    {
        const auto summary = row(c.db,
                                 R"SQL(
            SELECT COUNT(*) AS n, MIN(first_seen) started, MIN(CASE WHEN receipts=0 THEN height END) missing
            FROM evm_history_gaps WHERE chain_id=? AND height<=?
        )SQL",
                                 {id, last});
        gapCount = summary.at("n").get<size_t>();
        oldest = std::max<int64_t>(0, (nowMs() - summary.at("started").get<int64_t>()) / 1000);
        if (!summary.at("missing").is_null()) receiptHeight = summary.at("missing").get<int64_t>() - 1;
        for (auto& g : gaps)
            g["receipts"] = g.at("receipts") != 0;
        failedBlock = gaps.front().at("block_number");
        error = gaps.front().at("error");
        through = failedBlock.get<int64_t>() - 1;
    }
    else if (failed)
    {
        failedBlock = state.at("failed_block");
        error = state.at("error");
    }
    auto verified = [&](int64_t n) { return n < first ? J(nullptr) : J(n); };
    const auto totals = stale || (!p.at("latest").is_null() && p.at("latest") != last) ? counts(c, last) : p;
    J out = {{"chain_id", id},
             {"from_block", first},
             {"tip", v.head},
             {"indexed_through", verified(through)},
             {"verified_through",
              {{"headers", verified(last)},
               {"receipts", verified(receiptHeight)},
               {"frames", verified(through)},
               {"accesses", verified(through)}}},
             {"block_hash", stored(c, through)},
             {"complete", !stale && through == v.head && through >= first && !failed},
             {"transactions", totals.at("transactions")},
             {"receipt_count", totals.at("receipt_count")},
             {"failed_block", failedBlock},
             {"error", error},
             {"scanned_through", verified(last)},
             {"revision", v.revision},
             {"stale", stale},
             {"source_state", v.source},
             {"evidence_source", c.reference ? "compared" : "primary"},
             {"oldest_gap_seconds", oldest},
             {"gap_count", gapCount},
             {"gaps", std::move(gaps)}};
    if (!c.traceAddresses.empty())
    {
        auto selected = selectionStatus(c, last);
        int64_t bound = through;
        if (!selected.at("first_unresolved").is_null())
            bound = std::min(bound, selected.at("first_unresolved").get<int64_t>() - 1);
        selected["through"] = verified(bound);
        selected["complete"] = out.at("complete") == true && bound == v.head;
        out["selection"] = std::move(selected);
    }
    if (c.receiptsOnly) out["receipt_only"] = true;
    if (c.receiptsOnly || !c.traceAddresses.empty())
    {
        // No chain-wide negative claims can be made from partial execution paths.
        out["complete"] = false;
        out["indexed_through"] = out["block_hash"] = nullptr;
        out["verified_through"]["frames"] = out["verified_through"]["accesses"] = nullptr;
    }
    return out;
}

// Never hold the read snapshot during network I/O. A concurrent append can
// preserve the range. Replacements and repaired evidence require a fresh view.
J read(Context& c, const std::string& path, const J& request)
{
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        const auto v = view(c);
        sql(c.db, "SAVEPOINT history_snapshot");
        try
        {
            auto p = progress(c);
            if (v.revision != p.at("revision"))
            {
                sql(c.db, "RELEASE history_snapshot");
                continue;
            }
            auto result = coverage(c, v, p);
            if (path != "/index") result = readPage(c, path, request, v.last, result);
            sql(c.db, "RELEASE history_snapshot");
            return result;
        }
        catch (...)
        {
            sqlite3_exec(c.db, "ROLLBACK TO history_snapshot; RELEASE history_snapshot", nullptr, nullptr, nullptr);
            throw;
        }
    }
    fail(409, "The index changed during this read. Retry.", "index_busy");
}

bool reconcile(Context& c, const View& v)
{
    if (v.source == "provider_behind") return false;
    if (v.source == "reorg_pending")
    {
        ensureBlock(c.rpc, v.anchor);
        if (v.last >= c.startBlock) ensureBlock(c.rpc, {{"number", v.last}, {"hash", stored(c, v.last)}});
        atomic(
            c.db,
            [&]
            {
                if (progress(c).at("revision") != v.revision)
                    fail(409, "Index changed during reconciliation", "index_busy");
                sql(c.db, "DELETE FROM evm_history_blocks WHERE chain_id=? AND height>?", {c.chainId, v.last});
                sql(c.db, "UPDATE evm_history_config SET failed_block=NULL,error=NULL WHERE chain_id=?", {c.chainId});
                recount(c);
            });
    }
    sql(c.db,
        "INSERT OR IGNORE INTO evm_history_config(chain_id,genesis,first) VALUES (?,?,?)",
        {c.chainId, v.genesis, c.startBlock});
    return true;
}

// Prepare the hot inserts once per populated block. The referenced JSON and
// strings outlive sqlite3_step and the clearing of bindings in this scope.
using storage::sqlite::Statement;
void insert(const Statement& stmt, std::initializer_list<std::reference_wrapper<const J>> args)
{
    auto* raw = stmt.get();
    int i = 0;
    for (const J& arg : args)
    {
        ++i;
        int rc = SQLITE_MISUSE;
        if (arg.is_null())
            rc = sqlite3_bind_null(raw, i);
        else if (arg.is_boolean())
            rc = sqlite3_bind_int(raw, i, arg.get<bool>());
        else if (arg.is_number_integer())
            rc = sqlite3_bind_int64(raw, i, arg.get<int64_t>());
        else if (arg.is_string())
        {
            const auto& text = arg.get_ref<const std::string&>();
            rc = sqlite3_bind_text(raw, i, text.data(), static_cast<int>(text.size()), SQLITE_STATIC);
        }
        if (rc != SQLITE_OK)
        {
            stmt.reset();
            throw std::runtime_error("Could not bind indexed observation");
        }
    }
    const auto rc = stmt.step();
    stmt.reset();
    if (rc != SQLITE_DONE) throw std::runtime_error("Could not publish execution evidence");
}

void publishTransactions(Context& c, const J& block, bool evidenceOnly = false)
{
    if (block.at("txs").empty()) return;
    const J id = c.chainId;
    const auto& height = block.at("number");
    const Statement transaction(c.db, R"SQL(
        INSERT INTO evm_executions(chain_id,height,tx_index,tx_hash,success,data,value,return_data,gas_used)
        VALUES(?,?,?,?,?,?,?,?,?)
    )SQL");
    const Statement root(c.db, "INSERT INTO evm_receipt_roots VALUES(?,?,?,?,?,?)");
    const Statement observation(c.db, R"SQL(
        INSERT INTO evm_observations(chain_id,height,tx_index,step,ordinal,kind,sender,target,body)
        VALUES(?,?,?,?,?,?,?,?,?)
    )SQL");
    const Statement create(c.db, "INSERT INTO evm_created VALUES(?,?,?,?,?,?,?,?)");
    const Statement invoke(c.db, "INSERT INTO evm_invocations VALUES(?,?,?,?,?,?)");
    const J null = nullptr;
    for (const auto& tx : block.at("txs"))
    {
        const auto& i = tx.at("txIndex");
        const auto& data = tx.at("data").get_ref<const std::string&>();
        if (!evidenceOnly)
        {
            insert(transaction,
                   {id,
                    height,
                    i,
                    tx.at("txHash"),
                    tx.at("success"),
                    tx.at("data"),
                    tx.at("value"),
                    tx.at("rawOutput"),
                    tx.at("gas")});
            if (c.receiptsOnly) insert(root, {id, height, i, tx.at("from"), tx.at("to"), tx.at("contractAddress")});
            if (!c.traceAddresses.empty() && block.at("failure").is_null() && tx.at("selected") == true)
                sql(c.db,
                    R"SQL(
                    INSERT INTO evm_trace_selection(chain_id,height,tx_index,sender,target,creation,state,next_retry)
                    VALUES(?,?,?,?,?,?,'pending',?)
                )SQL",
                    {id, height, i, tx.at("from"), tx.at("to"), tx.at("contractAddress"), nowMs()});
        }
        if (!tx.contains("rows")) continue;
        const J selector = !tx.at("to").is_null() && data.size() >= 10 ? J(data.substr(0, 10)) : null;
        size_t ordinal = 0;
        for (const auto& obs : tx.at("rows"))
        {
            const auto& step = obs.at("step");
            const auto& to = obs.at("to");
            const auto& from = obs.at("from");
            const auto& body = obs.at("body");
            const J order = ordinal++;
            insert(observation, {id, height, i, step, order, obs.at("kind"), from, to, body});
            if (!obs.contains("op")) continue;
            const auto& op = obs.at("op");
            if (op == "CREATE" || op == "CREATE2")
                insert(create, {id, height, i, step, to, from, selector, body});
            else
                insert(invoke, {id, height, i, step, to, op == "TX" ? selector : null});
        }
    }
}

void publish(Context& c, const J& block, const J& previous)
{
    auto* db = c.db;
    auto id = c.chainId;
    const auto& height = block.at("number");
    const auto& failure = block.at("failure");
    const bool replacing = !previous.is_null();
    const bool keep = replacing && previous.at("receipts") != 0 && block.at("receipts") == false;
    const int64_t count = static_cast<int64_t>(block.at("txs").size());
    if (!keep)
    {
        if (replacing)
        {
            // Repairing evidence for the same block must preserve independently imported call frames.
            if (previous.at("hash") != block.at("hash") || previous.at("parent") != block.at("parent") ||
                (previous.at("receipts") != 0 && previous.at("tx_count") != count))
                fail(409, "Repair changed block identity", "reorg");
            if (previous.at("receipts") != 0)
            {
                const auto old = rows(db,
                                      "SELECT tx_hash,success,gas_used,data,value FROM evm_executions "
                                      "WHERE chain_id=? AND height=? ORDER BY tx_index",
                                      {id, height});
                if (old.size() != block.at("txs").size()) fail(409, "Receipt set changed during repair", "reorg");
                for (size_t i = 0; i < old.size(); ++i)
                {
                    const auto& tx = block.at("txs").at(i);
                    if (old[i].at("tx_hash") != tx.at("txHash") || old[i].at("data") != tx.at("data") ||
                        old[i].at("value") != tx.at("value") ||
                        (old[i].at("success") != 0) != tx.at("success").get<bool>() ||
                        old[i].at("gas_used") != std::to_string(tx.at("gas").get<uint64_t>()))
                        fail(409, "Transaction changed during repair", "reorg");
                }
            }
            sql(db, "DELETE FROM evm_history_gaps WHERE chain_id=? AND height=?", {id, height});
            sql(db, "DELETE FROM evm_executions WHERE chain_id=? AND height=?", {id, height});
            sql(db, "UPDATE evm_history_blocks SET tx_count=? WHERE chain_id=? AND height=?", {count, id, height});
        }
        else
            sql(db,
                "INSERT INTO evm_history_blocks(chain_id,height,hash,parent,tx_count,timestamp) VALUES(?,?,?,?,?,?)",
                {id, height, block.at("hash"), block.at("parent"), count, block.at("timestamp")});
        publishTransactions(c, block);
        sql(db,
            R"SQL(
                UPDATE evm_history_progress SET transactions=transactions+?,receipt_count=receipt_count+?,
                    revision=revision+? WHERE chain_id=?
            )SQL",
            {failure.is_null() && c.traceAddresses.empty() && !c.receiptsOnly ? count : 0,
             count - (replacing ? previous.at("tx_count").get<int64_t>() : 0),
             replacing,
             id});
    }
    if (!failure.is_null())
    {
        const auto attempts = (replacing ? previous.at("attempts").get<int64_t>() : 0) + 1;
        const auto wait = attempts == 1 ? 0 : std::min(3600, 1 << std::min<int64_t>(12, attempts));
        const auto now = nowMs();
        sql(db,
            "INSERT OR REPLACE INTO evm_history_gaps VALUES (?,?,?,?,?,?,?,?)",
            {id,
             height,
             failure.at("error"),
             attempts,
             failure.at("category"),
             keep || block.at("receipts") == true,
             now + wait * 1000,
             replacing ? previous.at("first_seen") : J(now)});
    }
    if (!replacing)
        sql(db,
            "UPDATE evm_history_config SET failed_block=NULL,error=NULL WHERE chain_id=? AND failed_block IS NOT NULL",
            {id});
}

int repair(Context& c, int limit, bool force, bool& bulkReceipts)
{
    if (!limit) return 0;
    auto gaps = rows(c.db,
                     R"SQL(
        SELECT g.*,b.hash,b.parent,b.tx_count FROM evm_history_gaps g
        JOIN evm_history_blocks b USING(chain_id,height)
        WHERE chain_id=? AND (? OR (next_retry<=? AND (category!='limit' OR attempts<2)))
        ORDER BY attempts,height LIMIT ?
    )SQL",
                     {c.chainId, force, nowMs(), limit});
    int used = 0;
    bool heavy = false;
    for (const auto& g : gaps)
    {
        const bool expensive = g.at("category") == "limit";
        if (expensive && heavy) continue;
        heavy |= expensive;
        ++used;
        J block;
        try
        {
            block =
                captureBlock(c, g.at("height").get<int64_t>(), g.at("parent"), g.at("hash"), expensive, bulkReceipts);
            ensureBlock(c.rpc, block);
        }
        catch (const Error& e)
        {
            if (e.code == "reorg" || e.code == "index_profile") throw;
            auto failure = diagnostic(e);
            sql(c.db,
                R"SQL(
                UPDATE evm_history_gaps SET error=?,category=?,attempts=attempts+1,next_retry=?
                WHERE chain_id=? AND height=?
            )SQL",
                {failure.at("error"), failure.at("category"), nowMs() + 5000, c.chainId, g.at("height")});
            continue;
        }
        atomic(c.db,
               [&]
               {
                   progress(c);
                   publish(c, block, g);
               });
    }
    return used;
}

// A contiguous sequence is anchored by the last block hash because each
// header commits to its parent. If the endpoint changes, only publish the
// prefix that can be rechecked individually. Never await RPC inside a write.
bool flush(Context& c, std::vector<J>& batch)
{
    if (batch.empty()) return true;
    auto verified = batch.size();
    J failure;
    try
    {
        ensureBlock(c.rpc, batch.back());
    }
    catch (const Error& e)
    {
        failure = diagnostic(e);
        verified = 0;
        for (; verified + 1 < batch.size(); ++verified)
        {
            try
            {
                ensureBlock(c.rpc, batch[verified]);
            }
            catch (const Error& mismatch)
            {
                failure = diagnostic(mismatch);
                break;
            }
        }
    }
    atomic(c.db,
           [&]
           {
               progress(c);
               for (size_t i = 0; i < verified; ++i)
                   publish(c, batch[i], nullptr);
               if (!failure.is_null())
                   sql(c.db,
                       "UPDATE evm_history_config SET failed_block=?,error=? WHERE chain_id=?",
                       {batch[verified].at("number"), failure.at("error"), c.chainId});
           });
    batch.clear();
    return failure.is_null();
}

bool smallBlock(const J& block)
{
    const auto& txs = block.at("txs");
    if (txs.size() > 64 || !block.at("failure").is_null()) return false;
    size_t bytes = 0;
    for (const auto& tx : txs)
    {
        bytes += tx.at("data").get_ref<const std::string&>().size();
        bytes += tx.at("rawOutput").get_ref<const std::string&>().size();
        if (tx.contains("rows"))
            for (const auto& obs : tx.at("rows"))
                bytes += obs.at("body").get_ref<const std::string&>().size();
        if (bytes > 262144) return false;
    }
    return true;
}

// Replay only the chosen transaction. Receipt fields and canonical block identities
// survive a missed trace, avoiding repeated block downloads during an outage.
void traceQueue(Context& c, bool force, int64_t ceiling)
{
    const J id = c.chainId;
    const auto now = nowMs();
    const auto policy = row(c.db, "SELECT retry_after FROM evm_trace_policy WHERE chain_id=?", {id});
    if (!force && policy.at("retry_after") > now) return;
    const auto due = rows(c.db,
                          R"SQL(
        SELECT height,tx_index FROM evm_trace_selection
        WHERE chain_id=? AND state!='verified' AND next_retry<=? AND height<=?
        ORDER BY next_retry,height,tx_index LIMIT ?
    )SQL",
                          {id, force ? safeInteger : now, ceiling, c.traceBatchSize});
    for (const auto& key : due)
    {
        const auto& height = key.at("height");
        const auto& index = key.at("tx_index");
        auto work = row(c.db,
                        R"SQL(
            SELECT b.hash,b.parent,b.timestamp,s.sender,s.target,s.creation,s.attempts,
                   t.tx_hash,t.data,t.success,t.value,t.gas_used
            FROM evm_trace_selection s JOIN evm_history_blocks b USING(chain_id,height)
            JOIN evm_executions t USING(chain_id,height,tx_index)
            WHERE s.chain_id=? AND s.height=? AND s.tx_index=? AND s.state!='verified'
        )SQL",
                        {id, height, index});
        if (work.is_null()) continue;
        J block = {{"number", height},
                   {"hash", work.at("hash")},
                   {"parent", work.at("parent")},
                   {"timestamp", work.at("timestamp")}};
        J tx = {{"txIndex", index},
                {"txHash", work.at("tx_hash")},
                {"data", work.at("data")},
                {"success", work.at("success") != 0},
                {"value", work.at("value")},
                {"gas", std::stoull(work.at("gas_used").get<std::string>())},
                {"from", work.at("sender")},
                {"to", work.at("target")},
                {"contractAddress", work.at("creation")}};
        J error;
        bool unavailable = false;
        try
        {
            traceSelected(c, block, tx, force);
            ensureBlock(c.rpc, block);
            if (c.reference) ensureBlock(c.reference, block);
        }
        catch (const Error& e)
        {
            if (e.code == "reorg" || e.code == "index_profile") throw;
            unavailable = e.rpcCode == -32601 || e.rpcCode == -32004;
            error = unavailable ? J("trace_method_unavailable") : diagnostic(e).at("error");
        }
        atomic(
            c.db,
            [&]
            {
                progress(c);
                if (stored(c, height.get<int64_t>()) != block.at("hash"))
                    fail(409, "Selection changed while tracing", "reorg");
                const int64_t delay =
                    unavailable ? 60000
                                : std::min<int64_t>(3600000, 5000LL << std::min(10, work.at("attempts").get<int>()));
                const auto retry = error.is_null() ? 0 : nowMs() + delay;
                sql(c.db,
                    R"SQL(
                UPDATE evm_trace_selection SET attempts=attempts+1,state=?,error=?,next_retry=?
                WHERE chain_id=? AND height=? AND tx_index=? AND state!='verified'
            )SQL",
                    {error.is_null() ? "verified" : "failed", error, retry, id, height, index});
                if (sqlite3_changes(c.db) != 1) fail(409, "Trace already processed", "index_busy");
                if (unavailable || policy.at("retry_after") != 0)
                    sql(c.db,
                        "UPDATE evm_trace_policy SET retry_after=? WHERE chain_id=?",
                        {unavailable ? retry : 0, id});
                if (!error.is_null()) return;
                sql(c.db,
                    "UPDATE evm_executions SET return_data=? WHERE chain_id=? AND height=? AND tx_index=?",
                    {tx.at("rawOutput"), id, height, index});
                block["txs"] = J::array({std::move(tx)});
                publishTransactions(c, block, true);
                sql(c.db,
                    "UPDATE evm_history_progress SET transactions=transactions+1,revision=revision+1 WHERE chain_id=?",
                    {id});
            });
        if (unavailable) break;
    }
}

J advance(Context& c, const J& body)
{
    fields(body, {"chain_id", "max_blocks", "retry_heavy"});
    const J max = body.value("max_blocks", J(16));
    check(max.is_number_integer() && max >= 1 && max <= 128, "Invalid max_blocks");
    check(!body.contains("retry_heavy") || body.at("retry_heavy").is_boolean(), "Invalid retry_heavy");
    const auto limit = max.get<int>();
    const bool force = body.value("retry_heavy", false);
    auto v = view(c);
    if (!reconcile(c, v)) return historyStatus(c);
    const auto start = v.last + 1;
    bool bulkReceipts = c.parallelRpc;
    const auto spent = repair(c, start > v.head || force ? limit : limit / 4, force, bulkReceipts);
    auto parent = stored(c, v.last);
    std::vector<J> batch;
    const size_t batchLimit = c.parallelRpc && !c.reference ? 8 : 1;
    batch.reserve(batchLimit);
    for (auto n = start; n <= v.head && n < start + limit - spent; ++n)
    {
        J block;
        try
        {
            block = captureBlock(c, n, parent, nullptr, false, bulkReceipts);
        }
        catch (const Error& e)
        {
            if (e.code == "index_profile") throw;
            if (!flush(c, batch)) break;
            sql(c.db,
                "UPDATE evm_history_config SET failed_block=?,error=? WHERE chain_id=?",
                {n, diagnostic(e).at("error"), c.chainId});
            break;
        }
        parent = block.at("hash");
        batch.push_back(std::move(block));
        if ((batch.size() >= batchLimit || !smallBlock(batch.back())) && !flush(c, batch)) break;
    }
    flush(c, batch);
    if (!c.traceAddresses.empty()) traceQueue(c, force, v.head);
    return historyStatus(c);
}
} // namespace

J stored(Context& c, int64_t height)
{
    if (height < c.startBlock) return nullptr;
    auto block = row(c.db, "SELECT hash FROM evm_history_blocks WHERE chain_id=? AND height=?", {c.chainId, height});
    return block.is_null() ? J(nullptr) : block.at("hash");
}
} // namespace execution

void initHistory(Context& c) { execution::setup(c); }
void verifyHistoryPolicy(Context& c) { execution::checkPolicy(c); }

J selectionStatus(Context& c, int64_t last)
{
    auto status = row(c.db,
                      R"SQL(
        SELECT count(*) candidates, count(*) FILTER(WHERE state='pending') pending,
          count(*) FILTER(WHERE state='failed') failed, count(*) FILTER(WHERE state='verified') verified,
          min(height) FILTER(WHERE state!='verified') first_unresolved
        FROM evm_trace_selection WHERE chain_id=? AND height<=?
    )SQL",
                      {c.chainId, last});
    status["addresses"] = c.traceAddresses;
    status["batch_size"] = c.traceBatchSize;
    status["retry_after_ms"] =
        row(c.db, "SELECT retry_after FROM evm_trace_policy WHERE chain_id=?", {c.chainId}).at("retry_after");
    return status;
}

void assertProfile(Context& c)
{
    if (!c.profileEnabled) fail(409, "Execution analysis requires a validated trace profile", "unsupported_chain");
}

J historyStatus(Context& c)
{
    if (!c.receiptsOnly) assertProfile(c);
    return execution::read(c, "/index", J::object());
}

J history(Context& c, const std::string& method, const std::string& path, const J& body)
{
    if (method == "GET" && path.starts_with("/observations/") && body.contains("scope"))
        return demandRelations(c, address(path.substr(14)), body, false);
    if (!c.receiptsOnly || (path != "/index" && path != "/execution")) assertProfile(c);
    check(body.is_object(), "Expected an object");
    if (method == "GET")
    {
        check(execution::numeric(body, "chain_id", -1) == c.chainId, "chain_id differs from configured network");
        if (path == "/index")
            fields(body, {"chain_id"});
        else if (path == "/execution")
            fields(body, {"chain_id", "tx_hash", "receipt_only"});
        else if (path == "/creations")
            fields(
                body,
                {"chain_id", "address", "creator", "selector", "selector_scope", "used", "strict", "cursor", "limit"});
        else if (path.starts_with("/observations/"))
            fields(body,
                   {"chain_id", "direction", "kind", "from_block", "to_block", "limit", "offset", "strict", "cursor"});
        else
            fail(404, "Unknown history route", "not_found");
        return execution::read(c, path, body);
    }
    if (method == "POST")
    {
        check(body.contains("chain_id") && body.at("chain_id").is_number_integer() && body.at("chain_id") == c.chainId,
              "chain_id differs from configured network");
        if (path == "/index") return execution::advance(c, body);
        if (path == "/simulate") return execution::simulate(c, body);
    }
    fail(405, "Unsupported history method", "bad_method");
}
} // namespace dcn::contracts
