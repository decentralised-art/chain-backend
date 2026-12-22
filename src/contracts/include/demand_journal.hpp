#pragma once
#include "common.hpp"
#include "crypto.hpp"
#include "demand.hpp"
#include "private_sqlite.hpp"
#include "unified.hpp"

#include <algorithm>
#include <charconv>
#include <mutex>
#include <optional>
#include <set>

namespace dcn::contracts
{
struct DemandEnvelope
{
    J query;
    std::string canonical, key;
    int64_t maxCalls = -1, maxCu = -1;

    DemandEnvelope(Context& context, J body) : query(std::move(body))
    {
        auto limit = [&](const char* name)
        {
            if (!query.contains(name)) return int64_t(-1);
            const auto v = query.at(name);
            check(v.is_number_integer() && (v.is_number_unsigned() || v.get<int64_t>() >= 0) &&
                      v.get<uint64_t>() <= 9007199254740991ULL,
                  "Invalid job cost limit");
            query.erase(name);
            return v.get<int64_t>();
        };
        maxCalls = limit("max_rpc_calls");
        maxCu = limit("max_rpc_cu");
        if (query.contains("idempotency_key"))
        {
            check(query["idempotency_key"].is_string(), "Expected an idempotency key");
            key = query["idempotency_key"].get<std::string>();
            check(!key.empty() && key.size() <= 128 &&
                      std::ranges::all_of(key, [](unsigned char c) { return c >= 33 && c <= 126; }),
                  "Use 1-128 printable ASCII characters without spaces for idempotency_key");
            query.erase("idempotency_key");
        }
        canonical = J::array({demandKey(context, query), maxCalls, maxCu}).dump();
    }
};

// One per project and chain. The process already holds the journal's exclusive writer lease.
// No RPC is issued while this mutex or the SQLite transaction is held.
class DemandJournal final
{
    Database store {nullptr, sqlite3_close_v2};
    sqlite3* db;
    std::mutex guard;
    std::vector<std::string> owners;
    static constexpr int64_t maxBytes = 64 * 1024 * 1024;
    static constexpr auto summary =
        "seq,job_id,request_id,state,created_at,started_at,finished_at,rpc_calls,rpc_cu,reference_calls,"
        "nullif(max_calls,-1) AS max_rpc_calls,nullif(max_cu,-1) AS max_rpc_cu,code,http_status,"
        "CASE WHEN finished_at IS NULL THEN NULL ELSE finished_at+86400 END AS expires_at";
    static std::string tag(const std::string& key, const std::string& value)
    {
        const auto bytes = crypto::hmacSha256(key, value);
        return base64url(std::string(bytes.begin(), bytes.end()));
    }
    static void missing() { fail(404, "Unknown or expired demand job", "job_not_found"); }
    static void inactive() { fail(409, "Demand job cancelled", "job_cancelled"); }
    static void unavailable() { fail(503, "Unable to persist demand status", "job_store_unavailable"); }
    void prune() { sql(db, "DELETE FROM jobs WHERE finished_at<=unixepoch()-86400"); }
    void record(const std::string& request, const std::string& id, const std::string& action)
    {
        sql(db, "INSERT INTO receipts(request_id,job_id,action) VALUES(?,?,?)", {request, id, action});
        sql(db, "DELETE FROM receipts WHERE seq<=(SELECT max(seq) FROM receipts)-100000");
    }
    J select(size_t owner, const std::string& id)
    {
        return row(db,
                   "SELECT * FROM jobs WHERE owner=? AND job_id=? AND "
                   "(finished_at IS NULL OR finished_at>unixepoch()-86400)",
                   {owners.at(owner), id});
    }
    void interrupt(const std::string& id)
    {
        sql(db,
            "UPDATE jobs SET state='interrupted',finished_at=unixepoch(),code='job_interrupted',"
            "message='Interrupted job. Inspect recorded attempts before a new submission',http_status=409 "
            "WHERE job_id=? AND finished_at IS NULL",
            {id});
    }

public:
    DemandJournal(const std::string& filename,
                  const std::string& project,
                  int64_t chain,
                  const std::string& lineage,
                  const J& grants,
                  bool bound = false)
    {
        const bool fresh = !std::filesystem::exists(filename);
        check(!bound || !fresh, "Missing durable job ledger", 503);
        native::privateSQLiteFile(filename, fresh);
        store = openDB(filename);
        db = store.get();
        sql(db, "PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL; PRAGMA foreign_keys=ON;");
        if (fresh || (!bound && row(db, "SELECT 1 FROM sqlite_schema LIMIT 1").is_null() &&
                      row(db, "PRAGMA application_id").at("application_id") == 0))
        {
            atomic(db,
                   [&]
                   {
                       sql(db, R"SQL(
                    PRAGMA application_id=1145261642;
                    PRAGMA user_version=1;
                    CREATE TABLE binding(project TEXT,chain INTEGER,lineage TEXT);
                    CREATE TABLE jobs(
                      seq INTEGER PRIMARY KEY AUTOINCREMENT,job_id TEXT NOT NULL UNIQUE,
                      owner TEXT NOT NULL,request_id TEXT NOT NULL UNIQUE,idem TEXT,
                      canonical TEXT NOT NULL,payload TEXT NOT NULL,
                      state TEXT NOT NULL CHECK(state IN ('queued','running','succeeded','failed','cancelled','interrupted')),
                      created_at INTEGER NOT NULL DEFAULT (unixepoch()),started_at INTEGER,finished_at INTEGER,
                      max_calls INTEGER NOT NULL,max_cu INTEGER NOT NULL,
                      rpc_calls INTEGER NOT NULL DEFAULT 0,rpc_cu INTEGER NOT NULL DEFAULT 0,
                      reference_calls INTEGER NOT NULL DEFAULT 0,
                      result TEXT,bytes INTEGER NOT NULL DEFAULT 0,http_status INTEGER,
                      code TEXT,message TEXT,retry INTEGER NOT NULL DEFAULT 0,
                      UNIQUE(owner,idem));
                    CREATE INDEX jobs_owner ON jobs(owner,seq);
                    CREATE INDEX jobs_expiry ON jobs(finished_at);
                    CREATE INDEX jobs_results ON jobs(finished_at,seq,bytes) WHERE bytes>0;
                    CREATE TABLE receipts(seq INTEGER PRIMARY KEY AUTOINCREMENT,request_id TEXT NOT NULL UNIQUE,
                        job_id TEXT NOT NULL REFERENCES jobs(job_id) ON DELETE CASCADE,
                        action TEXT NOT NULL,created_at INTEGER NOT NULL DEFAULT (unixepoch()));
                    CREATE INDEX receipts_job ON receipts(job_id,seq);
                )SQL");
                       sql(db, "INSERT INTO binding VALUES(?,?,?)", {project, chain, lineage});
                   });
        }
        check(row(db, "PRAGMA application_id").at("application_id") == 1145261642 &&
                  row(db, "PRAGMA user_version").at("user_version") == 1 &&
                  row(db, "SELECT count(*) n FROM binding").at("n") == 1 &&
                  !row(db, "SELECT 1 FROM binding WHERE project=? AND chain=? AND lineage=?", {project, chain, lineage})
                       .is_null(),
              "Wrong job journal identity or version",
              503);
        check(row(db, "PRAGMA quick_check(1)").at("quick_check") == "ok" &&
                  row(db, "PRAGMA foreign_key_check").is_null(),
              "Damaged job ledger",
              503);
        for (const auto& grant : grants)
        {
            const auto scopes = grant.at("scopes").get<std::set<std::string>>();
            owners.push_back(tag(grant.at("key"),
                                 J::array({"dcn-job-v1", project, chain, lineage, grant.at("client"), scopes}).dump()));
        }
    }

    // Work without a recorded dispatch can be resumed. A provider might have processed
    // an attempt even if its response was lost. Never silently issue that attempt twice.
    J recover(bool enabled)
    {
        std::lock_guard lock(guard);
        J pending = J::array();
        atomic(db,
               [&]
               {
                   prune();
                   for (auto& r : rows(db, "SELECT * FROM jobs WHERE finished_at IS NULL ORDER BY seq"))
                   {
                       const auto it = std::ranges::find(owners, r.at("owner").get<std::string>());
                       if (!enabled || it == owners.end() || r.at("rpc_calls") != 0)
                       {
                           interrupt(r.at("job_id"));
                           continue;
                       }
                       sql(db, "UPDATE jobs SET state='queued', started_at=NULL WHERE job_id=?", {r.at("job_id")});
                       r["credential"] = std::distance(owners.begin(), it);
                       pending.push_back(r);
                   }
               });
        return pending;
    }

    // This lookup and create() have a single caller on the serialized submission executor.
    J replay(size_t owner, const DemandEnvelope& e, const std::string& request)
    {
        if (e.key.empty()) return nullptr;
        std::lock_guard lock(guard);
        J result;
        atomic(db,
               [&]
               {
                   prune();
                   result = row(db,
                                "SELECT * FROM jobs WHERE owner=? AND idem=?",
                                {owners.at(owner), tag(owners.at(owner), e.key)});
                   if (result.is_null()) return;
                   if (result.at("canonical") != e.canonical)
                       fail(409, "Key already used for a different request or budget", "idempotency_conflict");
                   record(request, result.at("job_id"), "replay");
               });
        return result;
    }
    std::string coalescingKey(size_t owner, const DemandEnvelope& e) const
    {
        return e.canonical + ":" + (e.key.empty() ? "" : tag(owners.at(owner), e.key));
    }
    void create(size_t owner, const DemandEnvelope& e, const std::string& request, const std::string& id)
    {
        std::lock_guard lock(guard);
        atomic(db,
               [&]
               {
                   prune();
                   if (row(db, "SELECT count(*) n FROM jobs").at("n") >= 50000)
                       fail(503, "Job history capacity exhausted", "job_history_full");
                   sql(db,
                       "INSERT INTO jobs(job_id,owner,request_id,idem,canonical,payload,state,max_calls,max_cu) "
                       "VALUES(?,?,?,?,?,?,'queued',?,?)",
                       {id,
                        owners.at(owner),
                        request,
                        e.key.empty() ? J(nullptr) : J(tag(owners.at(owner), e.key)),
                        e.canonical,
                        e.query.dump(),
                        e.maxCalls,
                        e.maxCu});
                   record(request, id, "submit");
               });
    }
    void joined(const std::string& request, const std::string& id)
    {
        std::lock_guard lock(guard);
        record(request, id, "join");
    }
    bool start(const std::string& id)
    {
        std::lock_guard lock(guard);
        sql(db, "UPDATE jobs SET state='running',started_at=unixepoch() WHERE job_id=? AND state='queued'", {id});
        return sqlite3_changes(db) == 1;
    }
    void checkpoint(const std::string& id)
    {
        std::lock_guard lock(guard);
        if (row(db, "SELECT 1 FROM jobs WHERE job_id=? AND state='running'", {id}).is_null()) inactive();
    }
    void debit(const std::string& id, bool reference, int64_t cu)
    {
        std::lock_guard lock(guard);
        try
        {
            check(cu >= 0, "Negative CU", 503);
            sql(db,
                "UPDATE jobs SET rpc_calls=rpc_calls+1,rpc_cu=rpc_cu+?,reference_calls=reference_calls+? "
                "WHERE job_id=? AND state='running' AND (max_calls<0 OR rpc_calls<max_calls) "
                "AND (max_cu<0 OR ?<=max_cu-rpc_cu) AND rpc_cu<=9223372036854775807-?",
                {cu, reference, id, cu, cu});
            if (sqlite3_changes(db) == 1) return;
        }
        catch (...)
        {
            unavailable();
        }
        const auto curr = row(db, "SELECT state FROM jobs WHERE job_id=?", {id});
        if (curr.is_null()) unavailable();
        if (curr.at("state") != "running") inactive();
        fail(429, "Per-job RPC limit reached", "job_budget_exceeded");
    }
    void finish(const std::string& id, const std::string& data, const Error* failure)
    {
        std::lock_guard lock(guard);
        try
        {
            atomic(db,
                   [&]
                   {
                       if (failure)
                           sql(db,
                               "UPDATE jobs SET "
                               "state='failed',finished_at=unixepoch(),http_status=?,code=?,message=?,retry=? "
                               "WHERE job_id=? AND finished_at IS NULL",
                               {failure->status, failure->code, failure->what(), failure->retryAfterSeconds, id});
                       else
                           sql(db,
                               "UPDATE jobs SET "
                               "state='succeeded',finished_at=unixepoch(),http_status=200,result=?,bytes=? "
                               "WHERE job_id=? AND state='running'",
                               {data, data.size(), id});
                       if (!sqlite3_changes(db)) inactive();
                       if (!failure)
                       {
                           auto total = row(db, "SELECT coalesce(sum(bytes),0) total FROM jobs WHERE bytes>0")
                                            .at("total")
                                            .get<int64_t>();
                           while (total > maxBytes)
                           {
                               const auto old =
                                   row(db, "SELECT seq,bytes FROM jobs WHERE bytes>0 ORDER BY finished_at,seq LIMIT 1");
                               sql(db, "UPDATE jobs SET result=NULL,bytes=0 WHERE seq=?", {old.at("seq")});
                               total -= old.at("bytes").get<int64_t>();
                           }
                       }
                   });
        }
        catch (const Error& e)
        {
            if (e.code == "job_cancelled") throw;
            unavailable();
        }
        catch (...)
        {
            unavailable();
        }
    }
    J poll(size_t owner, const std::string& id)
    {
        std::lock_guard lock(guard);
        return select(owner, id);
    }
    J cancel(size_t owner, const std::string& id, const std::string& request)
    {
        std::lock_guard lock(guard);
        J value;
        atomic(db,
               [&]
               {
                   auto prior = select(owner, id);
                   if (prior.is_null()) missing();
                   sql(db,
                       "UPDATE jobs SET state='cancelled',finished_at=unixepoch(),http_status=409,code='job_cancelled',"
                       "message='Demand job cancelled' WHERE job_id=? AND finished_at IS NULL",
                       {id});
                   record(request, id, "cancel");
                   value = detail(owner, id);
               });
        return value;
    }
    J history(size_t owner, const J& params)
    {
        fields(params, {"job_id", "request_id", "limit", "before"});
        std::lock_guard lock(guard);
        if (params.contains("job_id") || params.contains("request_id"))
        {
            check(params.size() == 1, "Supply job_id or request_id alone");
            std::string id;
            if (params.contains("job_id"))
                id = params.at("job_id").get<std::string>();
            else
            {
                const auto job = row(db,
                                     "SELECT job_id FROM receipts WHERE request_id=? UNION ALL "
                                     "SELECT job_id FROM jobs WHERE request_id=? LIMIT 1",
                                     {params.at("request_id"), params.at("request_id")});
                if (job.is_null()) missing();
                id = job.at("job_id");
            }
            return detail(owner, id);
        }
        auto number = [&](const std::string& name, int64_t def)
        {
            if (!params.contains(name)) return def;
            const auto& text = params.at(name).get_ref<const std::string&>();
            int64_t x = 0;
            const auto [p, ec] = std::from_chars(text.data(), text.data() + text.size(), x);
            check(ec == std::errc {} && p == text.data() + text.size() && x > 0, "Invalid history pagination");
            return x;
        };
        const auto limit = number("limit", 25);
        check(limit <= 100, "Maximum 100 jobs");
        auto list =
            rows(db,
                 std::string("SELECT ") + summary +
                     " FROM jobs WHERE owner=? AND seq<? AND (finished_at IS NULL OR finished_at>unixepoch()-86400) "
                     "ORDER BY seq DESC LIMIT ?",
                 {owners.at(owner), number("before", INT64_MAX), limit + 1});
        J next;
        if (list.size() > static_cast<size_t>(limit))
        {
            list.erase(list.end() - 1);
            next = list.back().at("seq");
        }
        return {{"items", list}, {"next_before", next}};
    }

private:
    J detail(size_t owner, const std::string& id)
    {
        auto info = row(db,
                        std::string("SELECT ") + summary +
                            ",result IS NOT NULL AS result_retained FROM jobs WHERE owner=? AND job_id=? AND "
                            "(finished_at IS NULL OR finished_at>unixepoch()-86400)",
                        {owners.at(owner), id});
        if (info.is_null()) missing();
        info["result_retained"] = info.at("result_retained") == 1;
        info["requests"] = rows(db,
                                "SELECT request_id,action,created_at FROM receipts WHERE job_id=? "
                                "ORDER BY seq DESC LIMIT 100",
                                {id});
        return info;
    }
};
} // namespace dcn::contracts
