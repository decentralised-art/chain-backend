#pragma once

#include "common.hpp"
#include "demand_owner.hpp"
#include "hex.hpp"
#include "private_sqlite.hpp"
#include "unified.hpp"

#include <filesystem>
#include <limits>
#include <mutex>
#include <openssl/sha.h>

namespace dcn::contracts
{
// Services owns this private SQLite schema. Only the key digest is used for
// lookup. Neither a session token nor a key secret is copied into a job.
class TeamLedger final
{
    Database reader {nullptr, sqlite3_close_v2}, writer {nullptr, sqlite3_close_v2};
    std::mutex readLock, writeLock;

    static constexpr auto activeKey = R"SQL(
        SELECT k.id,k.project_id,k.version,k.can_follow,k.daily_cu key_day,k.monthly_cu key_month,
               p.owner_id,p.plan_id,min(p.daily_cu,b.daily_cu) project_day,
               min(p.monthly_cu,b.monthly_cu) project_month,
               a.daily_cu account_day,a.monthly_cu account_month,b.price_micro_usd
        FROM api_keys k JOIN projects p ON p.id=k.project_id
        JOIN plans b ON b.id=p.plan_id
        JOIN accounts a ON a.user_id=p.owner_id AND a.active=1
        JOIN accounts issuer ON issuer.user_id=k.created_by AND issuer.active=1
        JOIN members m ON m.project_id=k.project_id AND m.user_id=k.created_by
        WHERE k.revoked_at IS NULL AND m.role IN ('owner','editor') AND )SQL";

    [[noreturn]] static void unavailable()
    {
        fail(503, "Services metering store unavailable", "team_unavailable");
    }
    static void ensureCurrent(sqlite3* db)
    {
        int moved = 0;
        if (sqlite3_file_control(db, "main", SQLITE_FCNTL_HAS_MOVED, &moved) != SQLITE_OK || moved) unavailable();
    }
    static void validateStore(sqlite3* db)
    {
        ensureCurrent(db);
        if (row(db, "PRAGMA application_id").at("application_id") != 1145261618 ||
            row(db, "PRAGMA user_version").at("user_version") != 1 ||
            row(db, "PRAGMA journal_mode").at("journal_mode") != "wal" ||
            row(db, "SELECT count(*) n FROM sqlite_schema WHERE type='trigger' AND tbl_name='usage_events' "
                    "AND name IN ('add_daily','validate_event','no_erase','no_reprice')").at("n") != 4)
            unavailable();
    }
    static J followGrant(sqlite3* db, const DemandOwner& user)
    {
        auto grant = row(db, std::string(activeKey) +
                                 "k.id=? AND k.project_id=? AND k.version=? AND k.can_follow=1",
                         {user.key, user.project, user.version});
        if (grant.is_null()) fail(403, "Managed credential no longer active", "team_key_inactive");
        return grant;
    }
    static void allow(sqlite3* db, const J& grant, const std::string& day, int64_t cu)
    {
        const auto month = day.substr(0, 7);
        const auto totals = row(db, R"SQL(
            SELECT coalesce(sum(cu) FILTER(WHERE day=?1),0) account_day,
                   coalesce(sum(cu),0) account_month,
                   coalesce(sum(cu) FILTER(WHERE project_id=?2 AND day=?1),0) project_day,
                   coalesce(sum(cu) FILTER(WHERE project_id=?2),0) project_month,
                   coalesce(sum(cu) FILTER(WHERE key_id=?3 AND day=?1),0) key_day,
                   coalesce(sum(cu) FILTER(WHERE key_id=?3),0) key_month
            FROM usage_daily WHERE owner_id=?4 AND day BETWEEN ?5 AND ?6
        )SQL", {day, grant.at("project_id"), grant.at("id"), grant.at("owner_id"), month + "-01", month + "-31"});
        for (const auto* field : {"account_day", "account_month", "project_day", "project_month", "key_day", "key_month"})
        {
            const auto used = totals.at(field).get<int64_t>();
            const auto cap = grant.at(field).get<int64_t>();
            if (used < 0 || cap < 0 || cu < 0) unavailable();
            if (cu > cap - used)
                fail(429, "Managed daily or monthly CU budget exhausted", "team_budget_exceeded");
        }
    }

public:
    explicit TeamLedger(const std::string& filename, bool readOnly = false)
    {
        namespace fs = std::filesystem;
        const fs::path file(filename);
        const auto dir = file.parent_path();
        check(file.is_absolute() && fs::canonical(dir) == dir &&
                  (fs::status(dir).permissions() & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none,
              "Use a private Services metering directory", 503);
        native::privateSQLiteFile(file, false);
        reader = openDB(filename, true);
        sql(reader.get(), "PRAGMA busy_timeout=0");
        validateStore(reader.get());
        if (readOnly) return;
        sqlite3* db = nullptr;
        const auto rc = sqlite3_open_v2(filename.c_str(), &db,
                                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOFOLLOW | SQLITE_OPEN_FULLMUTEX, nullptr);
        writer.reset(db);
        check(rc == SQLITE_OK, "Cannot open Services metering store", 503);
        sql(db, "PRAGMA trusted_schema=OFF; PRAGMA foreign_keys=ON; PRAGMA busy_timeout=1000; PRAGMA synchronous=FULL;");
        validateStore(db);
        ensureCurrent(reader.get());
    }

    static std::string digest(const std::string& secret)
    {
        unsigned char bytes[SHA256_DIGEST_LENGTH];
        if (!SHA256(reinterpret_cast<const unsigned char*>(secret.data()), secret.size(), bytes)) unavailable();
        return chain::bytesToHex(bytes).substr(2);
    }
    DemandOwner authorize(const std::string& secret, const std::string& project, J& scopes)
    {
        if (!secret.starts_with("dcn2_") || secret.size() != 69 ||
            secret.find_first_not_of("0123456789abcdef", 5) != std::string::npos)
            fail(401, "Contracts API key required", "unauthorized");
        try
        {
            const auto hash = digest(secret);
            std::lock_guard lock(readLock);
            ensureCurrent(reader.get());
            const auto grant = row(reader.get(), std::string(activeKey) + "k.secret_hash=?", {hash});
            if (grant.is_null()) fail(401, "Contracts API key required", "unauthorized");
            if (!DemandOwner::validId(project) || grant.at("project_id") != project)
                fail(403, "Wrong project", "project_mismatch");
            const auto key = grant.at("id").get<std::string>();
            const auto version = grant.at("version").get<int64_t>();
            if (!DemandOwner::validId(key) || version <= 0) unavailable();
            scopes = J::array({"read"});
            if (grant.at("can_follow") == 1) scopes.push_back("follow");
            return {project, key, version};
        }
        catch (const Error& e)
        {
            if (e.code == "unauthorized" || e.code == "project_mismatch") throw;
            unavailable();
        }
        catch (...)
        {
            unavailable();
        }
    }
    void checkpoint(const DemandOwner& user)
    {
        try
        {
            std::lock_guard lock(readLock);
            ensureCurrent(reader.get());
            followGrant(reader.get(), user);
        }
        catch (const Error& e)
        {
            if (e.code == "team_key_inactive") throw;
            unavailable();
        }
        catch (...)
        {
            unavailable();
        }
    }

    // A worker advances the sequence only after the previous commit. An
    // interrupted process can therefore leave at most one unacknowledged event.
    J unacknowledged(const std::string& job, int64_t attempts, const J& owner)
    {
        std::lock_guard lock(readLock);
        ensureCurrent(reader.get());
        if (attempts < 0 || attempts == std::numeric_limits<int64_t>::max()) unavailable();
        return row(reader.get(), "SELECT cu,is_reference FROM usage_events WHERE event_id=? AND job_id=? "
                                 "AND project_id=? AND key_id=? AND key_version=?",
                   {job + ":" + std::to_string(attempts + 1), job, owner.at("project"), owner.at("key"),
                    owner.at("version")});
    }

    // One committed event per attempted dispatch. Unique event IDs prevent a
    // restart from spending again if the process lost a job-journal commit.
    void charge(const DemandOwner& user, const std::string& job, int64_t attempt, const std::string& method,
                int64_t cu, bool reference = false)
    {
        try
        {
            std::lock_guard lock(writeLock);
            auto* db = writer.get();
            if (!db) unavailable();
            atomic(db, [&]
            {
                validateStore(db);
                const auto grant = followGrant(db, user);
                const auto now = row(db, "SELECT date('now') day,unixepoch() ts");
                const auto day = now.at("day").get<std::string>();
                allow(db, grant, day, cu);
                const auto price = grant.at("price_micro_usd").get<int64_t>();
                if (price < 0 || (cu > 0 && price > std::numeric_limits<int64_t>::max() / cu)) unavailable();
                const auto before = sqlite3_total_changes64(db);
                sql(db, "INSERT INTO usage_events(event_id,owner_id,project_id,key_id,key_version,plan_id,job_id,"
                        "method,day,cu,micro_usd,created_at,is_reference) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)",
                    {job + ":" + std::to_string(attempt), grant.at("owner_id"), user.project, user.key, user.version,
                     grant.at("plan_id"), job, method, day, cu, cu * price, now.at("ts"), reference});
                if (sqlite3_total_changes64(db) - before != 2) unavailable();
            });
        }
        catch (const Error& e)
        {
            if (e.code == "team_key_inactive" || e.code == "team_budget_exceeded") throw;
            unavailable();
        }
        catch (...)
        {
            unavailable();
        }
    }
};
} // namespace dcn::contracts
