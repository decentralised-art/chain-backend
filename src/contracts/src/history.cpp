#include "history_internal.hpp"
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

int profile(const Context& c) { return c.reference ? 2 : 1; }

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
    return {{"chain_id", id},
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

void publishTransactions(Context& c, const J& block)
{
    if (block.at("txs").empty()) return;
    const J id = c.chainId;
    const auto& height = block.at("number");
    const Statement transaction(c.db, R"SQL(
        INSERT INTO evm_executions(chain_id,height,tx_index,tx_hash,success,data,value,return_data,gas_used)
        VALUES(?,?,?,?,?,?,?,?,?)
    )SQL");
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
        if (replacing) sql(db, "DELETE FROM evm_history_blocks WHERE chain_id=? AND height=?", {id, height});
        sql(db,
            "INSERT INTO evm_history_blocks(chain_id,height,hash,parent,tx_count,timestamp) VALUES(?,?,?,?,?,?)",
            {id, height, block.at("hash"), block.at("parent"), count, block.at("timestamp")});
        publishTransactions(c, block);
        sql(db,
            R"SQL(
                UPDATE evm_history_progress SET transactions=transactions+?,receipt_count=receipt_count+?,
                    revision=revision+? WHERE chain_id=?
            )SQL",
            {failure.is_null() ? count : 0,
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
        for (const auto& obs : tx.at("rows"))
            bytes += obs.at("body").get_ref<const std::string&>().size();
        if (bytes > 262144) return false;
    }
    return true;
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

void assertProfile(Context& c)
{
    if (!c.profileEnabled) fail(409, "Execution analysis requires a validated trace profile", "unsupported_chain");
}

J historyStatus(Context& c)
{
    assertProfile(c);
    return execution::read(c, "/index", J::object());
}

J history(Context& c, const std::string& method, const std::string& path, const J& body)
{
    assertProfile(c);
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
