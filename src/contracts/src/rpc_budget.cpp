#include "rpc_budget.hpp"

#include "crypto.hpp"
#include "private_sqlite.hpp"
#include "unified.hpp"

#include <algorithm>

namespace dcn::contracts
{
namespace
{
// Keep the cost history separate from graph and history transactions. A rollback
// of an index update cannot refund an RPC that has already reached its provider.
constexpr auto schema = R"SQL(
CREATE TABLE IF NOT EXISTS rpc_usage (
  day TEXT NOT NULL, method TEXT NOT NULL,
  calls INTEGER NOT NULL CHECK(calls >= 0),
  cu INTEGER NOT NULL CHECK(cu >= 0),
  rejected INTEGER NOT NULL CHECK(rejected >= 0),
  PRIMARY KEY(day,method)
) WITHOUT ROWID;
)SQL";

int64_t units(const J& value, bool allowZero)
{
    check(value.is_number_integer() && value >= (allowZero ? 0 : 1) && value.get<uint64_t>() <= 9007199254740991ULL,
          "Invalid RPC budget units");
    return value.get<int64_t>();
}
std::string utcDay(sqlite3* db) { return row(db, "SELECT date('now') AS day").at("day").get<std::string>(); }
} // namespace

namespace
{
constexpr auto ledgerSchema = R"SQL(
CREATE TABLE rpc_policy (
  id INTEGER PRIMARY KEY CHECK(id=1), policy TEXT NOT NULL, instance TEXT NOT NULL, sequence INTEGER NOT NULL
);
CREATE TABLE pin.rpc_guard (
  id INTEGER PRIMARY KEY CHECK(id=1), instance TEXT NOT NULL, sequence INTEGER NOT NULL
);
CREATE TABLE rpc_account_usage (
  day TEXT NOT NULL, provider TEXT NOT NULL, client TEXT NOT NULL, method TEXT NOT NULL,
  calls INTEGER NOT NULL CHECK(calls>=0), cu INTEGER NOT NULL CHECK(cu>=0), rejected INTEGER NOT NULL CHECK(rejected>=0),
  PRIMARY KEY(provider,day,client,method)
) WITHOUT ROWID;
CREATE TABLE rpc_account_holds (
  token TEXT NOT NULL, provider TEXT NOT NULL, client TEXT NOT NULL, day TEXT NOT NULL,
  cu INTEGER NOT NULL CHECK(cu>=0), expires INTEGER NOT NULL,
  PRIMARY KEY(token,provider)
) WITHOUT ROWID;
)SQL";

bool validLabel(const std::string& value)
{
    return !value.empty() && value.size() <= 128 &&
           value.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.") == value.npos;
}
struct Rates
{
    int64_t daily, monthly, clientDaily, clientMonthly, fallback, reserve;
    std::map<std::string, int64_t> prices;
    explicit Rates(const J& config)
    {
        fields(
            config,
            {"daily_cu", "monthly_cu", "default_cu", "methods", "client_daily_cu", "client_monthly_cu", "reserve_cu"});
        for (auto k : {"daily_cu", "monthly_cu", "default_cu", "client_daily_cu", "client_monthly_cu", "reserve_cu"})
            check(config.contains(k), "Incomplete account quota");
        daily = units(config.at("daily_cu"), false);
        monthly = units(config.at("monthly_cu"), false);
        clientDaily = units(config.at("client_daily_cu"), false);
        clientMonthly = units(config.at("client_monthly_cu"), false);
        fallback = units(config.at("default_cu"), false);
        reserve = units(config.at("reserve_cu"), false);
        if (config.contains("methods"))
        {
            const auto& methods = config.at("methods");
            check(methods.is_object() && methods.size() <= 128, "Invalid RPC prices");
            for (const auto& [name, cost] : methods.items())
            {
                check(validLabel(name), "Invalid RPC method");
                prices.emplace(name, units(cost, false));
            }
        }
    }
    int64_t price(const std::string& method) const
    {
        auto it = prices.find(method);
        return it == prices.end() ? fallback : it->second;
    }
};

struct Consumption
{
    int64_t today, month, clientDay, clientMonth, held, clientHeld, ticketHeld;
    Consumption(sqlite3* db,
                const std::string& provider,
                const std::string& day,
                const std::string& client = {},
                const std::string& token = {})
    {
        const auto monthPart = day.substr(0, 7);
        // Day 00 represents an adjustment to the month alone, e.g. before this machine started metering.
        const auto usage = row(db,
                               R"SQL(
          SELECT coalesce(sum(cu) FILTER(WHERE day=?),0) AS today, coalesce(sum(cu),0) AS total,
                 coalesce(sum(cu) FILTER(WHERE client=? AND day=?),0) AS client_today,
                 coalesce(sum(cu) FILTER(WHERE client=?),0) AS client_month
          FROM rpc_account_usage WHERE provider=? AND day BETWEEN ? AND ?
        )SQL",
                               {day, client, day, client, provider, monthPart + "-00", monthPart + "-31"});
        today = usage.at("today");
        month = usage.at("total");
        clientDay = usage.at("client_today");
        clientMonth = usage.at("client_month");
        const auto holds = row(db,
                               R"SQL(
          SELECT coalesce(sum(cu),0) AS total,coalesce(sum(cu) FILTER(WHERE client=?),0) AS by_client,
                 coalesce(sum(cu) FILTER(WHERE token=? AND client=?),0) AS ticket
          FROM rpc_account_holds WHERE provider=? AND day=? AND expires>unixepoch()
        )SQL",
                               {client, token, client, provider, day});
        held = holds.at("total");
        clientHeld = holds.at("by_client");
        ticketHeld = holds.at("ticket");
    }
    bool fits(const Rates& cap, int64_t wanted) const
    {
        // A held unit becomes spent at most once. Extra pages and retries need additional capacity.
        const int64_t extra = std::max<int64_t>(0, wanted - ticketHeld);
        return today + held + extra <= cap.daily && month + held + extra <= cap.monthly &&
               clientDay + clientHeld + extra <= cap.clientDaily &&
               clientMonth + clientHeld + extra <= cap.clientMonthly;
    }
};

void record(sqlite3* db,
            const std::string& day,
            const std::string& provider,
            const std::string& client,
            const std::string& method,
            int64_t price,
            bool denied = false)
{
    sql(db,
        R"SQL(
        INSERT INTO rpc_account_usage(day,provider,client,method,calls,cu,rejected)
        VALUES(?,?,?,?,?,?,?)
        ON CONFLICT(provider,day,client,method) DO UPDATE SET
          calls=calls+excluded.calls,cu=cu+excluded.cu,rejected=rejected+excluded.rejected
    )SQL",
        {day, provider, client, method, !denied && method != "@adjust", denied ? 0 : price, denied});
}

void warnAt(J& out, const std::string& window, int64_t spent, int64_t cap)
{
    for (int64_t pct : {50, 75, 100})
        if (spent * 100 >= cap * pct) out.push_back({{"window", window}, {"percent", pct}});
}
} // namespace

struct RpcBudget::Ledger
{
    std::mutex guard;
    Database db {nullptr, sqlite3_close_v2};
    std::string primary, reference, project, instance;
    const std::filesystem::path writerFile;
    std::string jobPrefix;
    bool started = false;
    std::map<std::string, Rates> providers;

    Ledger(const J& accounts, const std::string& projectId, const std::string& projectFile)
        : project(projectId), writerFile(projectFile + ".writer.sqlite")
    {
        namespace fs = std::filesystem;
        fields(accounts, {"path", "guard_path", "primary", "reference", "initialize", "providers", "floors"});
        const auto path = fs::path(accounts.value("path", ""));
        const bool initialize = accounts.value("initialize", false);
        check(validLabel(project) && path.is_absolute() && !path.filename().empty() &&
                  path.string().find('\0') == std::string::npos,
              "Invalid RPC account path or project");
        auto pin = fs::path(path.string() + ".pin");
        if (accounts.contains("guard_path"))
        {
            check(accounts.at("guard_path").is_string(), "Expected an absolute RPC guard path");
            pin = accounts.at("guard_path").get<std::string>();
            check(pin.is_absolute() && pin.has_filename() && pin.filename() != "." && pin.filename() != ".." &&
                      pin.string().find('\0') == std::string::npos,
                  "Invalid RPC guard path");
            // A restore of either data directory must not roll back this independent sequence.
            const auto guardFile = fs::weakly_canonical(pin);
            for (const auto& root : {path.parent_path(), fs::absolute(projectFile).parent_path()})
            {
                const auto relative = guardFile.lexically_relative(fs::weakly_canonical(root));
                check(!relative.empty() && *relative.begin() == "..",
                      "RPC guard must be outside the account and project directories");
            }
        }
        primary = accounts.value("primary", "");
        reference = accounts.value("reference", "");
        check(primary != reference && accounts.contains("providers"), "Independent RPC accounts required");
        const J& policy = accounts.at("providers");
        check(policy.is_object() && policy.size() == 2 && policy.contains(primary) && policy.contains(reference),
              "Expected quotas for both RPC providers");
        for (auto& [name, v] : policy.items())
        {
            check(validLabel(name), "Invalid provider identifier");
            providers.try_emplace(name, v);
        }
        // Keep this ledger independent of project snapshots. Never create a replacement
        // for either half of an existing pair, even when bootstrapping is enabled.
        const bool exists = fs::exists(path), pinned = fs::exists(pin);
        check((exists && pinned) || (initialize && !exists && !pinned), "Incomplete RPC account ledger", 503);
        check(!fs::is_symlink(path) && !fs::is_symlink(pin) &&
                  (!exists || (fs::is_regular_file(path) && fs::is_regular_file(pin) && !fs::equivalent(path, pin))),
              "Invalid RPC account files",
              503);
        db = openDB(path.string());
        {
            auto pinDb = openDB(pin.string());
        }
        auto* conn = db.get();
        sql(conn, "ATTACH DATABASE ? AS pin", {pin.string()});
        // SQLite atomically commits across attached files using a super-journal in rollback mode.
        sql(conn,
            "PRAGMA main.journal_mode=DELETE; PRAGMA pin.journal_mode=DELETE;"
            "PRAGMA main.synchronous=FULL; PRAGMA pin.synchronous=FULL;");
        atomic(conn,
               [&]
               {
                   const bool fresh = row(conn, "SELECT 1 FROM main.sqlite_schema WHERE name='rpc_policy'").is_null();
                   if (fresh)
                   {
                       check(initialize && !exists && !pinned &&
                                 row(conn, "SELECT 1 FROM main.sqlite_schema LIMIT 1").is_null() &&
                                 row(conn, "SELECT 1 FROM pin.sqlite_schema LIMIT 1").is_null(),
                             "Missing RPC account policy",
                             503);
                       sql(conn, ledgerSchema);
                       sql(conn, "INSERT INTO rpc_policy VALUES(1,?,hex(randomblob(16)),0)", {policy.dump()});
                       sql(conn, "INSERT INTO pin.rpc_guard SELECT 1,instance,sequence FROM rpc_policy");
                   }
                   const auto meta = row(conn, "SELECT instance,policy FROM main.rpc_policy WHERE id=1");
                   check(!meta.is_null() && meta.at("policy") == policy.dump(), "RPC account policy mismatch", 503);
                   instance = meta.at("instance").get<std::string>();
                   validate();
                   const auto floors = accounts.value("floors", J::object());
                   check(floors.is_object(), "Invalid RPC reconciliation");
                   const auto day = utcDay(conn);
                   for (const auto& [name, v] : floors.items())
                   {
                       check(providers.contains(name), "Unknown RPC account");
                       fields(v, {"day_cu", "month_cu"});
                       const auto targetDay = units(v.value("day_cu", J(0)), true);
                       const auto targetMonth = units(v.value("month_cu", J(0)), true);
                       const Consumption usage(conn, name, day);
                       const auto addDay = std::max<int64_t>(0, targetDay - usage.today);
                       if (addDay) record(conn, day, name, "@reconciled", "@adjust", addDay);
                       if (targetMonth > usage.month + addDay)
                           record(conn,
                                  day.substr(0, 7) + "-00",
                                  name,
                                  "@reconciled",
                                  "@adjust",
                                  targetMonth - usage.month - addDay);
                   }
                   if (!floors.empty()) advance();
               });
    }

    void validate()
    {
        if (row(db.get(),
                R"SQL(
            SELECT 1 FROM main.rpc_policy a JOIN pin.rpc_guard b
            ON a.id=b.id AND a.instance=b.instance AND a.sequence=b.sequence WHERE a.id=1 AND a.instance=?
        )SQL",
                {instance})
                .is_null())
            fail(503, "Stale or mismatched RPC account ledger", "rpc_ledger_mismatch");
    }
    void advance()
    {
        sql(db.get(), "UPDATE main.rpc_policy SET sequence=sequence+1; UPDATE pin.rpc_guard SET sequence=sequence+1;");
    }
    std::string owner(const std::string& client) const
    {
        if (client.empty()) return project + ":@background";
        check(validLabel(client), "Invalid quota client");
        return project + ":" + client;
    }
    void reclaimJobs(const std::string& lineage)
    {
        std::lock_guard lock(guard);
        check(!started && validLabel(lineage) && writerFile.is_absolute(), "Invalid RPC writer startup", 503);
        // The caller already holds both writer leases. A private, stable nonce
        // belongs to this deployment, not the shared provider account. Like the
        // lease files, it is excluded from snapshots (*.writer.sqlite), so a
        // restored copy cannot reclaim another writer's in-flight reservations.
        native::privateSQLiteFile(writerFile, !std::filesystem::exists(writerFile));
        auto writer = openDB(writerFile.string());
        sql(writer.get(), "PRAGMA synchronous=FULL;");
        atomic(writer.get(), [&]
        {
            sql(writer.get(), "CREATE TABLE IF NOT EXISTS rpc_writer(id INTEGER PRIMARY KEY CHECK(id=1), "
                              "nonce TEXT NOT NULL);"
                              "INSERT OR IGNORE INTO rpc_writer VALUES(1,hex(randomblob(32)));");
        });
        const auto nonce = row(writer.get(), "SELECT nonce FROM rpc_writer WHERE id=1").at("nonce").get<std::string>();
        check(nonce.size() == 64 && nonce.find_first_not_of("0123456789ABCDEF") == nonce.npos,
              "Invalid RPC writer identity", 503);
        const auto tag = crypto::hmacSha256(nonce, J::array({"dcn-job-hold-v1", project, lineage}).dump());
        const auto prefix = "J1." + base64url(std::string(tag.begin(), tag.end())) + ".";
        atomic(db.get(), [&]
        {
            validate();
            // Legacy untagged holds are deliberately left to expire. Never
            // refund usage or delete a different project's or writer's holds.
            sql(db.get(), "DELETE FROM rpc_account_holds WHERE substr(token,1,length(?))=? AND instr(client,?)=1",
                {prefix, prefix, project + ":"});
            if (sqlite3_changes(db.get())) advance();
        });
        jobPrefix = prefix;
        started = true;
    }
    std::string hold(const std::string& client)
    {
        std::lock_guard lock(guard);
        started = true;
        const std::string label = owner(client);
        auto* conn = db.get();
        std::string token;
        atomic(conn,
               [&]
               {
                   validate();
                   const auto day = utcDay(conn);
                   sql(conn, "DELETE FROM rpc_account_holds WHERE day<>? OR expires<=unixepoch()", {day});
                   for (const auto& [name, cap] : providers)
                   {
                       if (!Consumption(conn, name, day, label).fits(cap, cap.reserve))
                       {
                           record(conn, day, name, label, "@admission", 0, true);
                           advance();
                           return;
                       }
                   }
                   token = jobPrefix + row(conn, "SELECT hex(randomblob(16)) AS token").at("token").get<std::string>();
                   for (const auto& [name, cap] : providers)
                       sql(conn,
                           "INSERT INTO rpc_account_holds(token,provider,client,day,cu,expires) VALUES "
                           "(?,?,?,?,?,unixepoch()+900)",
                           {token, name, label, day, cap.reserve});
                   advance();
               });
        if (token.empty()) fail(429, "Cannot reserve RPC units for this job", "rpc_budget_exceeded");
        return token;
    }

    void release(const std::string& token)
    {
        std::lock_guard lock(guard);
        atomic(db.get(),
               [&]
               {
                   validate();
                   sql(db.get(), "DELETE FROM rpc_account_holds WHERE token=?", {token});
                   advance();
               });
    }

    void charge(const std::string& method, bool control, const std::string& client, const std::string& token,
                RpcBudget& meter)
    {
        std::lock_guard lock(guard);
        const auto label = owner(client);
        const auto& provider = control ? reference : primary;
        const auto& cap = providers.at(provider);
        const auto price = cap.price(method);
        auto* conn = db.get();
        bool denied = false;
        atomic(conn,
               [&]
               {
                   validate();
                   const auto day = utcDay(conn);
                   const Consumption usage(conn, provider, day, label, token);
                   denied = !usage.fits(cap, price);
                   if (!denied && usage.ticketHeld)
                       sql(conn,
                           "UPDATE rpc_account_holds SET cu=max(cu-?,0) WHERE token=? AND provider=? AND client=?",
                           {price, token, provider, label});
                   record(conn, day, provider, label, method, price, denied);
                   advance();
                   // An account refusal must leave the project allowance intact. A project
                   // refusal throws here and rolls back both the account debit and any hold.
                   if (!denied)
                   {
                       if (meter.db)
                           meter.chargeProject(method, control, price);
                       else
                           debitJob(method, control, price);
                   }
               });
        if (denied) fail(429, "RPC account or client quota exhausted", "rpc_budget_exceeded");
    }

    void snapshot(J& result)
    {
        std::lock_guard lock(guard);
        auto* conn = db.get();
        atomic(conn,
               [&]
               {
                   validate();
                   const auto day = utcDay(conn);
                   const auto month = day.substr(0, 7);
                   result["day"] = day;
                   result["month"] = month;
                   result["primary"] = primary;
                   result["reference"] = reference;
                   for (const auto& [name, cap] : providers)
                   {
                       const Consumption usage(conn, name, day);
                       J alerts = J::array();
                       warnAt(alerts, "day", usage.today, cap.daily);
                       warnAt(alerts, "month", usage.month, cap.monthly);
                       auto aggregate = row(conn,
                                            R"SQL(
                    SELECT coalesce(sum(calls) FILTER(WHERE day=?),0) AS calls_day, coalesce(sum(calls),0) AS calls_month,
                           coalesce(sum(rejected) FILTER(WHERE day=?),0) AS rejected_day, coalesce(sum(rejected),0) AS rejected_month
                    FROM rpc_account_usage WHERE provider=? AND day BETWEEN ? AND ?
                )SQL",
                                            {day, day, name, month + "-00", month + "-31"});
                       auto clients = rows(conn,
                                           R"SQL(
                    SELECT client,coalesce(sum(cu) FILTER(WHERE day=?),0) AS used_day_cu, sum(cu) AS used_month_cu,
                           sum(rejected) AS rejected_month
                    FROM rpc_account_usage WHERE provider=? AND day BETWEEN ? AND ? AND instr(client,?)=1 GROUP BY client
                )SQL",
                                           {day, name, month + "-00", month + "-31", project + ":"});
                       for (auto& c : clients)
                       {
                           auto& warnings = c["alerts"] = J::array();
                           warnAt(warnings, "day", c.at("used_day_cu"), cap.clientDaily);
                           warnAt(warnings, "month", c.at("used_month_cu"), cap.clientMonthly);
                       }
                       aggregate.update(J {{"daily_cu", cap.daily},
                                           {"monthly_cu", cap.monthly},
                                           {"used_day_cu", usage.today},
                                           {"used_month_cu", usage.month},
                                           {"reserved_cu", usage.held},
                                           {"reserve_cu", cap.reserve},
                                           {"alerts", alerts},
                                           {"client_daily_cu", cap.clientDaily},
                                           {"client_monthly_cu", cap.clientMonthly},
                                           {"clients", clients}});
                       result["providers"][name] = std::move(aggregate);
                   }
               });
    }
};

struct RpcBudget::Reservation
{
    std::shared_ptr<Ledger> ledger;
    std::string token;
    Reservation(const std::shared_ptr<Ledger>& account, const std::string& client)
        : ledger(account), token(ledger->hold(client))
    {
    }
    Reservation(const Reservation&) = delete;
    Reservation& operator=(const Reservation&) = delete;
    ~Reservation()
    {
        try
        {
            ledger->release(token);
        }
        catch (...)
        { /* On storage failure an unused reservation expires conservatively. */
        }
    }
};

thread_local RpcBudget::Scope* RpcBudget::scope = nullptr;
RpcBudget::Scope::Scope(std::string clientId,
                        std::shared_ptr<Reservation> reservation,
                        std::function<void(const std::string&, bool, int64_t)> onDebit,
                        std::function<void()> onCheck)
    : client(std::move(clientId)), ticket(std::move(reservation)), debit(std::move(onDebit)),
      checkJob(std::move(onCheck)), previous(scope)
{
    scope = this;
}
RpcBudget::Scope::~Scope() { scope = previous; }

void RpcBudget::reclaimJobs(const std::string& lineage)
{
    if (ledger) ledger->reclaimJobs(lineage);
}

std::shared_ptr<RpcBudget::Reservation> RpcBudget::reserve(const std::string& client)
{
    return ledger ? std::make_shared<Reservation>(ledger, client) : nullptr;
}

void RpcBudget::checkpoint()
{
    if (scope && scope->checkJob) scope->checkJob();
}

void RpcBudget::debitJob(const std::string& method, bool reference, int64_t cu)
{
    // The durable attempt is the point of no return. A callback rejection rolls
    // back both quotas and the hold. A crash before dispatch can overcount one
    // reserved attempt, but cannot allow a dispatched attempt to be forgotten.
    if (scope && scope->debit) scope->debit(method, reference, cu);
}

void RpcBudget::charge(const std::string& method, bool reference)
{
    checkpoint();
    if (ledger)
    {
        const auto ticket = scope ? scope->ticket : nullptr;
        ledger->charge(method, reference, scope ? scope->client : "",
                       ticket && ticket->ledger == ledger ? ticket->token : "", *this);
    }
    else if (db)
        chargeProject(method, reference, cost(method));
}

J RpcBudget::pricing() const
{
    const auto schedule = [&](bool reference)
    {
        if (!ledger) return J {{"default_cu", defaultCost}, {"methods", prices}};
        const auto& rates = ledger->providers.at(reference ? ledger->reference : ledger->primary);
        return J {{"default_cu", rates.fallback}, {"methods", rates.prices}};
    };
    return {{"unit", "configured_cu"}, {"primary", schedule(false)}, {"reference", schedule(true)}};
}
J RpcBudget::snapshot()
{
    auto result = db ? projectSnapshot() : J::object();
    if (ledger) ledger->snapshot(result);
    return result;
}

RpcBudget::RpcBudget(const std::string& path, const J& config, const J& accounts, const std::string& project)
{
    check(!config.is_null() || !accounts.is_null(), "Missing RPC limits");
    if (!accounts.is_null()) ledger = std::make_shared<Ledger>(accounts, project, path);
    if (config.is_null()) return;
    fields(config, {"daily_cu", "monthly_cu", "default_cu", "methods"});
    check(config.contains("daily_cu") && config.contains("monthly_cu") && config.contains("default_cu"),
          "Expected daily, monthly and fallback RPC costs");
    dailyLimit = units(config.at("daily_cu"), false);
    monthlyLimit = units(config.at("monthly_cu"), false);
    defaultCost = units(config.at("default_cu"), false);
    if (config.contains("methods"))
    {
        const auto& methods = config.at("methods");
        check(methods.is_object() && methods.size() <= 128, "Expected at most 128 RPC prices");
        for (const auto& [method, price] : methods.items())
        {
            check(!method.empty() && method.size() <= 128 &&
                      std::ranges::all_of(method,
                                          [](char c)
                                          {
                                              return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                                                     (c >= '0' && c <= '9') || c == '_';
                                          }),
                  "Invalid RPC method name");
            prices.emplace(method, units(price, true));
        }
    }

    db = openDB(path);
    sql(db.get(), "PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL;");
    sql(db.get(), schema);
}

int64_t RpcBudget::cost(const std::string& method) const
{
    const auto it = prices.find(method);
    return it == prices.end() ? defaultCost : it->second;
}

void RpcBudget::chargeProject(const std::string& method, bool reference, int64_t jobCost)
{
    const auto price = cost(method);
    std::lock_guard lock(guard);
    bool denied = false;
    atomic(db.get(),
           [&]
           {
               // BEGIN IMMEDIATE serializes the check and charge across connections.
               const auto day = utcDay(db.get());
               const auto month = day.substr(0, 7);
               const auto used = row(db.get(),
                                     R"SQL(
            SELECT coalesce(sum(CASE WHEN day=? THEN cu ELSE 0 END),0) AS today,
                   coalesce(sum(cu),0) AS this_month
            FROM rpc_usage WHERE day BETWEEN ? AND ?
        )SQL",
                                     {day, month + "-01", month + "-31"});
               denied = price > 0 && (used.at("today").get<int64_t>() > dailyLimit - price ||
                                      used.at("this_month").get<int64_t>() > monthlyLimit - price);
               sql(db.get(),
                   R"SQL(
            INSERT INTO rpc_usage(day,method,calls,cu,rejected) VALUES (?,?,?,?,?)
            ON CONFLICT(day,method) DO UPDATE SET
                calls=calls+excluded.calls, cu=cu+excluded.cu, rejected=rejected+excluded.rejected
        )SQL",
                   {day, method, !denied, denied ? 0 : price, denied});
               if (!denied) debitJob(method, reference, jobCost);
           });
    if (denied) fail(429, "RPC cost would exceed the daily or monthly allowance", "rpc_budget_exceeded");
}

J RpcBudget::projectSnapshot()
{
    std::lock_guard lock(guard);
    const auto day = utcDay(db.get());
    const auto month = day.substr(0, 7);
    int64_t usedDay = 0, usedMonth = 0, rejectedDay = 0, rejectedMonth = 0;
    J methods = J::object();
    for (const auto& [method, price] : prices)
        methods[method] = {
            {"cost_cu", price}, {"calls_day", 0}, {"calls_month", 0}, {"used_day_cu", 0}, {"used_month_cu", 0}};

    auto records = rows(db.get(),
                        R"SQL(
        SELECT method, sum(calls) AS calls_month, sum(cu) AS used_month_cu, sum(rejected) AS rejected_month,
               sum(CASE WHEN day=? THEN calls ELSE 0 END) AS calls_day,
               sum(CASE WHEN day=? THEN cu ELSE 0 END) AS used_day_cu,
               sum(CASE WHEN day=? THEN rejected ELSE 0 END) AS rejected_day
        FROM rpc_usage WHERE day BETWEEN ? AND ? GROUP BY method
    )SQL",
                        {day, day, day, month + "-01", month + "-31"});
    for (const auto& item : records)
    {
        const auto& name = item.at("method").get_ref<const std::string&>();
        usedDay += item.at("used_day_cu").get<int64_t>();
        usedMonth += item.at("used_month_cu").get<int64_t>();
        rejectedDay += item.at("rejected_day").get<int64_t>();
        rejectedMonth += item.at("rejected_month").get<int64_t>();
        methods[name] = {{"cost_cu", cost(name)},
                         {"calls_day", item.at("calls_day")},
                         {"calls_month", item.at("calls_month")},
                         {"used_day_cu", item.at("used_day_cu")},
                         {"used_month_cu", item.at("used_month_cu")}};
    }
    return {{"day", day},
            {"month", month},
            {"daily_cu", dailyLimit},
            {"monthly_cu", monthlyLimit},
            {"default_cu", defaultCost},
            {"used_day_cu", usedDay},
            {"used_month_cu", usedMonth},
            {"rejected_day", rejectedDay},
            {"rejected_month", rejectedMonth},
            {"methods", std::move(methods)}};
}

std::shared_ptr<RpcBudget> makeRpcBudget(const std::string& path,
                                         const J& config,
                                         const J& accounts,
                                         const std::string& project)
{
    return config.is_null() && accounts.is_null() ? nullptr
                                                  : std::make_shared<RpcBudget>(path, config, accounts, project);
}
} // namespace dcn::contracts
