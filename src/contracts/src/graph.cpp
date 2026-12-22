#include "graph_internal.hpp"
#include "demand.hpp"
#include "tx.hpp"

namespace dcn::contracts
{
using namespace graph_detail;

void initGraph(Context& c)
{
    check(c.chainId > 0 && c.chainId <= maxPosition, "Invalid chain id");
    atomic(
        c.db,
        [&]
        {
            sql(c.db, R"SQL(

CREATE TABLE IF NOT EXISTS evm_dependency_edges (
    chain_id INTEGER NOT NULL,
    owner TEXT NOT NULL,
    role TEXT NOT NULL,
    target TEXT,
    evidence TEXT NOT NULL,
    start_block INTEGER NOT NULL,
    block_hash TEXT NOT NULL,
    end_block INTEGER,
    tx_hash TEXT,
    sequence INTEGER NOT NULL,
    PRIMARY KEY (chain_id, owner, role, start_block, sequence),
    CHECK (end_block IS NULL OR end_block >= start_block)
);
CREATE UNIQUE INDEX IF NOT EXISTS evm_dependency_current
    ON evm_dependency_edges (chain_id, owner, role) WHERE end_block IS NULL;
CREATE INDEX IF NOT EXISTS evm_dependency_reverse
    ON evm_dependency_edges (chain_id, target, end_block, start_block);
CREATE INDEX IF NOT EXISTS evm_dependency_forward
    ON evm_dependency_edges (chain_id, owner, end_block, start_block);
CREATE TABLE IF NOT EXISTS evm_dependency_watches (
    chain_id INTEGER NOT NULL,
    owner TEXT NOT NULL,
    role TEXT NOT NULL,
    spec TEXT NOT NULL,
    start_block INTEGER NOT NULL,
    start_hash TEXT NOT NULL,
    tx_hash TEXT,
    cursor INTEGER,
    cursor_hash TEXT,
    failure INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (chain_id, owner, role)
);
CREATE TABLE IF NOT EXISTS evm_graph_tip(chain_id INTEGER PRIMARY KEY,height INTEGER NOT NULL,hash TEXT);
CREATE TABLE IF NOT EXISTS evm_rule_audit (
    chain_id INTEGER NOT NULL, owner TEXT NOT NULL, role TEXT NOT NULL, action TEXT NOT NULL,
    old_hash TEXT NOT NULL, new_hash TEXT, changed_at INTEGER NOT NULL, previous TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS evm_disabled_roles (
    chain_id INTEGER NOT NULL, owner TEXT NOT NULL, role TEXT NOT NULL,
    PRIMARY KEY (chain_id,owner,role),
    FOREIGN KEY(chain_id,owner,role) REFERENCES evm_dependency_watches(chain_id,owner,role) ON DELETE CASCADE
);
CREATE TABLE IF NOT EXISTS evm_role_periods (
  chain_id INTEGER NOT NULL, owner TEXT NOT NULL, role TEXT NOT NULL,
  version INTEGER NOT NULL, spec TEXT NOT NULL, tx_hash TEXT,
  start_block INTEGER NOT NULL, start_hash TEXT NOT NULL,
  end_block INTEGER NOT NULL, through INTEGER, through_hash TEXT,
  disabled INTEGER NOT NULL, canonical INTEGER NOT NULL,
  PRIMARY KEY (chain_id,owner,role,version)
);
CREATE INDEX IF NOT EXISTS evm_role_by_tx ON evm_role_periods(chain_id,owner,role,tx_hash,version);
CREATE TABLE IF NOT EXISTS evm_archived_edges (
  chain_id INTEGER NOT NULL, owner TEXT NOT NULL, role TEXT NOT NULL, version INTEGER NOT NULL,
  target TEXT, evidence TEXT NOT NULL, start_block INTEGER NOT NULL, block_hash TEXT NOT NULL,
  end_block INTEGER, tx_hash TEXT, sequence INTEGER NOT NULL,
  PRIMARY KEY (chain_id,owner,role,version,start_block,sequence)
);
CREATE TABLE IF NOT EXISTS evm_graph_prefix (
  revision INTEGER PRIMARY KEY AUTOINCREMENT, chain_id INTEGER NOT NULL,
  height INTEGER NOT NULL, UNIQUE (chain_id,height)
);
CREATE TRIGGER IF NOT EXISTS evm_prefix_INSERT AFTER INSERT ON evm_dependency_edges
BEGIN
    DELETE FROM evm_graph_prefix WHERE chain_id=NEW.chain_id AND height>=NEW.start_block;
    INSERT INTO evm_graph_prefix(chain_id,height) VALUES(NEW.chain_id,NEW.start_block);
END;
CREATE TRIGGER IF NOT EXISTS evm_prefix_DELETE AFTER DELETE ON evm_dependency_edges
BEGIN
    DELETE FROM evm_graph_prefix WHERE chain_id=OLD.chain_id AND height>=OLD.start_block;
    INSERT INTO evm_graph_prefix(chain_id,height) VALUES(OLD.chain_id,OLD.start_block);
END;
CREATE TRIGGER IF NOT EXISTS evm_prefix_UPDATE AFTER UPDATE OF end_block ON evm_dependency_edges
BEGIN
    DELETE FROM evm_graph_prefix WHERE chain_id=NEW.chain_id AND height>=coalesce(NEW.end_block,OLD.end_block,NEW.start_block);
    INSERT INTO evm_graph_prefix(chain_id,height) VALUES(NEW.chain_id,coalesce(NEW.end_block,OLD.end_block,NEW.start_block));
END;
CREATE TABLE IF NOT EXISTS evm_graph_migrations(name TEXT PRIMARY KEY);
)SQL");
            for (const std::string table : {"evm_dependency_watches", "evm_dependency_edges"})
            {
                if (row(c.db, "SELECT 1 FROM pragma_table_info(?) WHERE name='version'", {table}).is_null())
                    sql(c.db, "ALTER TABLE " + table + " ADD COLUMN version INTEGER NOT NULL DEFAULT 1");
            }
            sql(c.db, "INSERT OR IGNORE INTO evm_graph_migrations VALUES('versioned-rules')");
            if (sqlite3_changes(c.db))
            {
                for (const std::string table : {"evm_dependency_edges", "evm_dependency_watches", "evm_disabled_roles"})
                    for (const auto op : {"INSERT", "UPDATE", "DELETE"})
                        sql(c.db, "DROP TRIGGER IF EXISTS " + table + "_rev_" + op);
                sql(c.db,
                    R"(INSERT OR IGNORE INTO evm_dependency_watches(chain_id,owner,role,spec,start_block,start_hash,tx_hash)
                SELECT chain_id,owner,role,json_object('role',role,'initial',coalesce(target,?)),
                       start_block,block_hash,tx_hash FROM evm_dependency_edges
                WHERE evidence='declared' AND end_block IS NULL)",
                    {zeroAddress});
            }
            // A cursor for event-assisted sampling cannot certify full getter coverage.
            sql(c.db, "INSERT OR IGNORE INTO evm_graph_migrations VALUES('every-block-getter')");
            if (sqlite3_changes(c.db))
                sql(c.db, R"(DELETE FROM evm_dependency_edges
                WHERE (chain_id,owner,role) IN (
                  SELECT chain_id,owner,role FROM evm_dependency_watches
                  WHERE json_extract(spec,'$.selector') IS NOT NULL AND json_extract(spec,'$.event') IS NOT NULL
                );
                UPDATE evm_dependency_watches SET cursor=NULL,cursor_hash=NULL
                WHERE json_extract(spec,'$.selector') IS NOT NULL AND json_extract(spec,'$.event') IS NOT NULL;)");
        });
}

namespace
{
bool validRole(const J& value)
{
    if (!value.is_string()) return false;
    const auto& text = value.get_ref<const std::string&>();
    return !text.empty() && text.size() <= 64 &&
           text.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.-") ==
               std::string::npos;
}

J resolveFragment(const J& abi, const std::string& type, const std::string& selector)
{
    J found;
    for (const auto& fragment : abi)
    {
        if (fragment.at("type") != type) continue;
        if (fragment.at("name") != selector && abiSignature(fragment) != selector &&
            (!selector.starts_with("0x") || abiSelector(fragment) != lower(selector)))
            continue;
        requireRule(found.is_null(), "Invalid or ambiguous dependency signature");
        found = fragment;
    }
    requireRule(!found.is_null(), "Unknown dependency signature");
    return found;
}

J decodeRules(const J& abi, const J& rules)
{
    requireRule(rules.is_array() && rules.size() <= 32, "Expected at most 32 dependencies");
    validateAbi(abi);
    std::set<std::string> seen;
    auto specs = J::array();
    for (const auto& rule : rules)
    {
        requireRule(rule.is_object(), "Invalid dependency fields");
        for (const auto& [key, v] : rule.items())
            requireRule(key == "role" || key == "address" || key == "getter" || key == "event" || key == "field",
                        "Invalid dependency fields");
        const auto role = field(rule, "role");
        requireRule(validRole(role) && seen.insert(role).second,
                    "Use unique roles of 1–64 ASCII letters, digits, dot, underscore or hyphen");
        requireRule(rule.contains("address") || rule.contains("getter") || rule.contains("event"),
                    "Dependency requires address, getter or event");
        requireRule(rule.contains("event") == rule.contains("field"), "Event and field must be provided together");
        for (const std::string key : {"getter", "event", "field"})
            if (rule.contains(key))
                requireRule(rule.at(key).is_string() && !rule.at(key).get_ref<const std::string&>().empty() &&
                                rule.at(key).get_ref<const std::string&>().size() <= 512,
                            "Invalid dependency " + key);
        J spec = {{"role", role}, {"initial", nullptr}};
        if (rule.contains("address"))
        {
            requireRule(rule.at("address").is_string(), "Invalid dependency address");
            spec["initial"] = address(rule.at("address"));
        }
        if (rule.contains("getter"))
        {
            const auto fn = resolveFragment(abi, "function", rule.at("getter"));
            requireRule(field(fn, "inputs").empty() && field(fn, "outputs").size() == 1 &&
                            fn.at("outputs").at(0).at("type") == "address",
                        "Dependency getter must have zero arguments and a single address result");
            spec["selector"] = abiSelector(fn);
        }
        if (rule.contains("event"))
        {
            const auto event = resolveFragment(abi, "event", rule.at("event"));
            requireRule(!event.value("anonymous", false), "Dependency requires a non-anonymous ABI event");
            const auto inputs = field(event, "inputs");
            for (size_t i = 0; i < inputs.size(); ++i)
            {
                if (field(inputs.at(i), "name") != rule.at("field")) continue;
                requireRule(!spec.contains("fieldIndex") && inputs.at(i).at("type") == "address",
                            "Expected a unique named address field");
                spec["fieldIndex"] = i;
            }
            requireRule(spec.contains("fieldIndex"), "Expected a unique named address field");
            spec["event"] = eventSpec(event);
        }
        specs.push_back(std::move(spec));
    }
    return specs;
}

J readRole(Context& c, const J& owner, const J& role)
{
    return row(c.db,
               R"(SELECT w.*,d.role IS NOT NULL AS disabled
        FROM evm_dependency_watches w LEFT JOIN evm_disabled_roles d USING(chain_id,owner,role)
        WHERE w.chain_id=? AND w.owner=? AND w.role=?)",
               {c.chainId, owner, role});
}

// Archive all evidence before truncating the live [start, end) intervals.
void retire(Context& c, const J& watch, int64_t end, const J& through, const J& proof, bool canonical)
{
    const auto& owner = watch.at("owner");
    const auto& role = watch.at("role");
    const int64_t version = watch.at("version");
    const auto key = J::array({c.chainId, owner, role, version});
    int64_t start = watch.at("start_block");
    if (watch.at("disabled") == 1)
    {
        const auto prev = row(c.db,
                              R"(SELECT end_block FROM evm_role_periods
            WHERE chain_id=? AND owner=? AND role=? AND version=?)",
                              {c.chainId, owner, role, version - 1});
        if (!prev.is_null()) start = prev.at("end_block");
    }
    sql(c.db,
        "INSERT INTO evm_role_periods VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)",
        {c.chainId,
         owner,
         role,
         version,
         watch.at("spec"),
         watch.at("tx_hash"),
         start,
         watch.at("start_hash"),
         std::max(start, end),
         through,
         proof,
         watch.at("disabled"),
         canonical});
    sql(c.db,
        R"(INSERT INTO evm_archived_edges
        SELECT chain_id,owner,role,version,target,evidence,start_block,block_hash,end_block,tx_hash,sequence
        FROM evm_dependency_edges WHERE chain_id=? AND owner=? AND role=? AND version=?)",
        key);
    if (!canonical)
        sql(c.db, "DELETE FROM evm_dependency_edges WHERE chain_id=? AND owner=? AND role=? AND version=?", key);
    sql(c.db,
        R"(UPDATE evm_role_periods SET end_block=max(start_block,?) WHERE chain_id=? AND owner=? AND role=? AND end_block>?)",
        {end, c.chainId, owner, role, end});
    sql(c.db,
        "DELETE FROM evm_dependency_edges WHERE chain_id=? AND owner=? AND role=? AND start_block>=?",
        {c.chainId, owner, role, end});
    sql(c.db,
        R"(UPDATE evm_dependency_edges SET end_block=? WHERE chain_id=? AND owner=? AND role=?
        AND (end_block IS NULL OR end_block>?))",
        {end, c.chainId, owner, role, end});
}

void disable(Context& c, const J& key)
{
    sql(c.db, "INSERT INTO evm_disabled_roles VALUES (?,?,?)", key);
    sql(c.db,
        R"(UPDATE evm_dependency_watches SET cursor=NULL,cursor_hash=NULL,failure=0,version=version+1
        WHERE chain_id=? AND owner=? AND role=?)",
        key);
}

J registerRules(Context& c, const std::string& owner, const J& specs, const J& block, bool allowConflicts)
{
    const auto height = field(block, "number"), hash = field(block, "hash"), tx = field(block, "tx_hash");
    requireRule(position(height) && hashValid(hash) && (tx.is_null() || hashValid(tx)), "Invalid block evidence");
    auto conflicts = J::array();
    atomic(
        c.db,
        [&]
        {
            auto count = row(c.db,
                             "SELECT count(*) n FROM evm_dependency_watches WHERE chain_id=? AND owner=?",
                             {c.chainId, owner})
                             .at("n")
                             .get<int>();
            for (const auto& spec : specs)
            {
                const auto& role = spec.at("role");
                const auto key = J::array({c.chainId, owner, role});
                const auto current = readRole(c, owner, role);
                const auto decision = row(c.db,
                                          R"(SELECT version,disabled,canonical FROM evm_role_periods
                WHERE chain_id=? AND owner=? AND role=? AND tx_hash=? ORDER BY version DESC LIMIT 1)",
                                          {c.chainId, owner, role, tx});
                const bool disabled =
                    !decision.is_null() && decision.at("disabled") == 1 && decision.at("canonical") == 0;
                if (!current.is_null())
                {
                    if (J::parse(current.at("spec").get<std::string>()) != spec ||
                        current.at("start_block") != height || current.at("start_hash") != hash)
                    {
                        if (!allowConflicts)
                            fail(409, "Role already has a different rule or starting block", "role_conflict");
                        conflicts.push_back(role);
                        continue;
                    }
                    // A public follow can precede a deployment's canonical re-inclusion.
                    if (!tx.is_null() && current.at("tx_hash").is_null())
                    {
                        if (disabled && current.at("disabled") == 0 &&
                            current.at("version") == decision.at("version").get<int64_t>() + 1)
                        {
                            retire(c, current, current.at("start_block"), nullptr, nullptr, false);
                            disable(c, key);
                        }
                        sql(c.db,
                            "UPDATE evm_dependency_watches SET tx_hash=? WHERE chain_id=? AND owner=? AND role=? AND "
                            "tx_hash IS NULL",
                            {tx, c.chainId, owner, role});
                    }
                    continue;
                }
                requireRule(++count <= 32, "An address may have at most 32 roles");
                const auto next = row(c.db,
                                      "SELECT coalesce(max(version),0)+1 AS next FROM evm_role_periods WHERE "
                                      "chain_id=? AND owner=? AND role=?",
                                      key)
                                      .at("next");
                sql(c.db,
                    R"(INSERT INTO evm_dependency_watches(chain_id,owner,role,spec,start_block,start_hash,tx_hash,version)
                         VALUES(?,?,?,?,?,?,?,?))",
                    {c.chainId, owner, role, spec.dump(), height, hash, tx, next});
                if (disabled)
                    sql(c.db, "INSERT INTO evm_disabled_roles VALUES (?,?,?)", key);
                else if (!spec.at("initial").is_null())
                    record(c, readRole(c, owner, role), spec.at("initial"), "declared", height, hash, tx, -1);
            }
        });
    return conflicts;
}

J follow(Context& c, const J& body)
{
    fields(body, {"chain_id", "address", "from_block", "abi", "dependencies"});
    auto owner = address(body.value("address", ""));
    auto start = field(body, "from_block");
    check(position(start), "Invalid from_block");
    auto specs = decodeRules(field(body, "abi"), field(body, "dependencies"));
    check(!specs.empty() && std::ranges::all_of(specs, [](const J& rule) { return rule.at("initial").is_null(); }),
          "Follow requires dynamic dependencies without initial address declarations");
    const auto confirmed = tip(c).at("number").get<int64_t>();
    check(start <= confirmed, "from_block exceeds confirmed tip");
    auto anchor = header(c.rpc, start);
    if (pinned(c.rpc, "eth_getCode", {owner}, anchor) == "0x")
        fail(404, "Address has no contract code at the starting block", "no_code");
    registerRules(c, owner, specs, anchor, false);
    syncGraph(c, confirmed, owner);
    return graphStatus(c, owner);
}

J change(Context& c, const J& body)
{
    fields(body,
           {"chain_id",
            "address",
            "role",
            "action",
            "expected_hash",
            "expected_version",
            "abi",
            "dependency",
            "from_block"});
    auto owner = address(body.value("address", ""));
    const auto role = field(body, "role"), expected = field(body, "expected_hash"),
               version = field(body, "expected_version");
    requireRule(validRole(role) && hashValid(expected) && position(version) && version > 0,
                "Expected role, prior block hash and positive version");
    const auto action = field(body, "action"), from = field(body, "from_block");
    const bool replacing = action == "replace", disabling = action == "disable";
    const auto confirmed = tip(c).at("number").get<int64_t>();
    requireRule(disabling ? !body.contains("from_block")
                          : ((action == "reanchor" || replacing) && position(from) && from <= confirmed),
                "Invalid change");
    requireRule(replacing ? (field(field(body, "dependency"), "role") == role && field(body, "abi").is_array())
                          : (!body.contains("abi") && !body.contains("dependency")),
                "Only replacement accepts an ABI and one matching rule");
    const auto prior = readRole(c, owner, role);
    if (prior.is_null()) fail(404, "Unknown role", "unknown_role");
    if (prior.at("start_hash") != lower(expected)) fail(409, "The role has a different start hash", "stale_anchor");
    if (prior.at("version") != version) fail(409, "Read the current role version before changing it", "stale_version");
    if (disabling && prior.at("disabled") == 1) fail(409, "Role is already disabled", "already_disabled");
    if (field(readAnchor(c), "number") > confirmed || prior.at("cursor") > confirmed ||
        (disabling && prior.at("start_block") > confirmed))
        fail(409, "Wait for the provider to catch up", "stale_tip");
    auto spec = replacing ? decodeRules(body.at("abi"), J::array({body.at("dependency")})).at(0)
                          : J::parse(prior.at("spec").get<std::string>());
    J hash;
    if (!disabling)
    {
        const auto anchor = header(c.rpc, from);
        if (pinned(c.rpc, "eth_getCode", {owner}, anchor) == "0x") fail(404, "No code at new anchor", "no_code");
        hash = anchor.at("hash");
        if (hash != blockHash(c, from)) fail(409, "New anchor changed", "reorg");
        if (!replacing && (spec.contains("selector") || spec.contains("event"))) spec["initial"] = nullptr;
    }
    const auto end = disabling ? confirmed : from.get<int64_t>();
    bool canonical = true;
    J through, proof;
    if (prior.at("disabled") == 0 && end > prior.at("start_block") && !prior.at("cursor").is_null())
    {
        auto cursor = prior.at("cursor").get<int64_t>();
        through = std::min(cursor, end - 1);
        canonical = prior.at("cursor_hash") == blockHash(c, cursor);
        if (canonical) proof = blockHash(c, through);
    }
    atomic(c.db,
           [&]
           {
               if (readRole(c, owner, role) != prior) fail(409, "Role changed", "stale_version");
               auto audit = prior;
               audit.update({{"decision_block", confirmed},
                             {"effective_block", end},
                             {"next_version", version.get<int64_t>() + 1},
                             {"next_spec", spec}});
               sql(c.db,
                   "INSERT INTO evm_rule_audit VALUES(?,?,?,?,?,?,unixepoch(),?)",
                   {c.chainId, owner, role, action, prior.at("start_hash"), hash, audit.dump()});
               retire(c, prior, end, through, proof, canonical);
               const auto key = J::array({c.chainId, owner, role});
               if (disabling)
                   disable(c, key);
               else
               {
                   sql(c.db, "DELETE FROM evm_disabled_roles WHERE chain_id=? AND owner=? AND role=?", key);
                   sql(c.db,
                       R"(UPDATE evm_dependency_watches SET start_block=?,start_hash=?,tx_hash=NULL,spec=?,
                cursor=NULL,cursor_hash=NULL,failure=0,version=version+1 WHERE chain_id=? AND owner=? AND role=?)",
                       {from, hash, spec.dump(), c.chainId, owner, role});
               }
           });
    syncGraph(c, confirmed, owner);
    return graphStatus(c, owner);
}
} // namespace

void validateDependencies(const J& abi, const J& rules) { decodeRules(abi, rules); }

J registerDeployment(Context& c, const std::string& owner, const J& abi, const J& dependencies, const J& block)
{
    return registerRules(c, address(owner), decodeRules(abi, dependencies), block, true);
}

void removeDeployment(Context& c, const std::string& owner, const std::string& txHash)
{
    atomic(c.db,
           [&]
           {
               auto watches = rows(c.db,
                                   "SELECT role FROM evm_dependency_watches WHERE chain_id=? AND owner=? AND tx_hash=?",
                                   {c.chainId, owner, txHash});
               for (const auto& watch : watches)
               {
                   const auto prior = readRole(c, owner, watch.at("role"));
                   retire(c, prior, prior.at("start_block"), nullptr, nullptr, false);
                   const auto key = J::array({c.chainId, owner, watch.at("role")});
                   sql(c.db, "DELETE FROM evm_disabled_roles WHERE chain_id=? AND owner=? AND role=?", key);
                   sql(c.db, "DELETE FROM evm_dependency_watches WHERE chain_id=? AND owner=? AND role=?", key);
               }
           });
}

J graph(Context& c, const std::string& method, const std::string& path, const J& body)
{
    const bool get = method == "GET";
    if (get ? queryNumber(body, "chain_id", -1) != c.chainId
            : !position(field(body, "chain_id")) || body.at("chain_id") != c.chainId)
        fail(400, "chain_id differs from configured network", "wrong_network");
    if (get)
    {
        if (path == "/watch")
        {
            fields(body, {"chain_id", "address"});
            return graphStatus(c, body.contains("address") ? address(body.at("address")) : "");
        }
        if (path == "/deployments") return searchCatalogue(c, body);
        if (path.starts_with("/deployments/"))
        {
            fields(body, {"chain_id"});
            const auto anchor = assertCatalogue(c);
            auto contract = deployment(c, address(path.substr(13)));
            contract["catalogue_anchor"] = anchor;
            return contract;
        }
        if (path.starts_with("/dependencies/"))
        {
            const auto root = address(path.substr(14));
            if (body.contains("scope")) return demandRelations(c, root, body, true);
            return snapshot(c, root, body);
        }
    }
    if (method == "POST")
    {
        if (path == "/watch") return change(c, body);
        if (path == "/follow") return follow(c, body);
        if (path == "/discover") return discover(c, body);
    }
    fail(404, "Unknown route", "not_found");
}
} // namespace dcn::contracts
