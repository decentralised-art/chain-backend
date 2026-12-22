#include "tx_internal.hpp"

#include <charconv>
#include <chrono>
#include <cmath>
#include <openssl/sha.h>

namespace dcn::contracts
{
using std::string;

void initTransactions(Context& c)
{
    sql(c.db, R"SQL(
PRAGMA journal_mode=WAL;
PRAGMA foreign_keys=ON;
PRAGMA busy_timeout=5000;
CREATE TABLE IF NOT EXISTS evm_intents (
  id TEXT PRIMARY KEY, chain_id INTEGER NOT NULL, expires_at INTEGER NOT NULL,
  payload TEXT NOT NULL, tx_hash TEXT UNIQUE
);
CREATE INDEX IF NOT EXISTS evm_nonce_leases ON evm_intents (
  chain_id, json_extract(payload,'$.transaction.from'), json_extract(payload,'$.transaction.nonce'), expires_at
);
CREATE TABLE IF NOT EXISTS evm_orphaned_deployments (
  position INTEGER PRIMARY KEY AUTOINCREMENT,
  chain_id INTEGER NOT NULL, tx_hash TEXT NOT NULL UNIQUE REFERENCES evm_intents(tx_hash)
);
CREATE TABLE IF NOT EXISTS evm_contracts (
  chain_id INTEGER NOT NULL, address TEXT NOT NULL, name TEXT NOT NULL, owner TEXT NOT NULL,
  tx_hash TEXT NOT NULL UNIQUE, block_number INTEGER NOT NULL, block_hash TEXT NOT NULL,
  code_hash TEXT NOT NULL, abi TEXT NOT NULL, dependencies TEXT NOT NULL,
  PRIMARY KEY(chain_id,address)
);
CREATE INDEX IF NOT EXISTS evm_contract_list ON evm_contracts(chain_id,block_number DESC,address);

CREATE TABLE IF NOT EXISTS evm_compilations (
  artifact_hash TEXT PRIMARY KEY,
  compiler TEXT NOT NULL,
  bytecode_hash TEXT NOT NULL,
  abi_digest TEXT NOT NULL,
  runtime_template_hash TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS evm_source_units (
  artifact_hash TEXT NOT NULL REFERENCES evm_compilations(artifact_hash) ON DELETE CASCADE,
  source_hash TEXT NOT NULL, license TEXT, PRIMARY KEY(artifact_hash,source_hash)
);
CREATE TABLE IF NOT EXISTS evm_replacements (
  original_id TEXT PRIMARY KEY REFERENCES evm_intents(id),
  replacement_id TEXT NOT NULL UNIQUE REFERENCES evm_intents(id)
);
CREATE TABLE IF NOT EXISTS evm_request_keys (
  chain_id INTEGER NOT NULL,
  request_key TEXT NOT NULL,
  digest TEXT NOT NULL,
  id TEXT NOT NULL UNIQUE REFERENCES evm_intents(id),
  PRIMARY KEY(chain_id, request_key)
);
CREATE TABLE IF NOT EXISTS evm_outcomes (
  id TEXT PRIMARY KEY REFERENCES evm_intents(id),
  state TEXT NOT NULL,
  result TEXT,
  updated_at INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS evm_anchors (
  id TEXT PRIMARY KEY REFERENCES evm_intents(id),
  chain_id INTEGER NOT NULL,
  block_number INTEGER NOT NULL,
  block_hash TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS evm_anchor_tip ON evm_anchors(chain_id,block_number DESC);
CREATE TABLE IF NOT EXISTS evm_anchor_revision (
  chain_id INTEGER PRIMARY KEY, revision INTEGER NOT NULL, verified INTEGER NOT NULL
);
CREATE TRIGGER IF NOT EXISTS evm_anchor_INSERT AFTER INSERT ON evm_anchors
BEGIN
    INSERT INTO evm_anchor_revision VALUES(NEW.chain_id,1,0)
    ON CONFLICT(chain_id) DO UPDATE SET revision=revision+1;
END;
CREATE TRIGGER IF NOT EXISTS evm_anchor_UPDATE AFTER UPDATE ON evm_anchors
BEGIN
    INSERT INTO evm_anchor_revision VALUES(NEW.chain_id,1,0)
    ON CONFLICT(chain_id) DO UPDATE SET revision=revision+1;
END;
CREATE TRIGGER IF NOT EXISTS evm_anchor_DELETE AFTER DELETE ON evm_anchors
BEGIN
    INSERT INTO evm_anchor_revision VALUES(OLD.chain_id,1,0)
    ON CONFLICT(chain_id) DO UPDATE SET revision=revision+1;
END;
CREATE TABLE IF NOT EXISTS evm_attempts (
  id TEXT NOT NULL REFERENCES evm_intents(id),
  ordinal INTEGER NOT NULL,
  tx_hash TEXT NOT NULL,
  started_at INTEGER NOT NULL,
  outcome TEXT NOT NULL,
  PRIMARY KEY(id, ordinal)
);
CREATE TABLE IF NOT EXISTS evm_recovery (
  position INTEGER PRIMARY KEY AUTOINCREMENT,
  chain_id INTEGER NOT NULL,
  id TEXT NOT NULL UNIQUE REFERENCES evm_intents(id)
);
CREATE INDEX IF NOT EXISTS evm_recovery_queue ON evm_recovery(chain_id, position);
CREATE TABLE IF NOT EXISTS evm_provenance (
  tx_hash TEXT PRIMARY KEY REFERENCES evm_intents(tx_hash),
  detail TEXT NOT NULL
);
)SQL");
    atomic(
        c.db,
        [&]
        {
            sql(c.db,
                "INSERT OR IGNORE INTO evm_anchor_revision SELECT ?,"
                "EXISTS(SELECT 1 FROM evm_anchors WHERE chain_id=?),0",
                {c.chainId, c.chainId});
            sql(c.db,
                "INSERT OR IGNORE INTO evm_anchors SELECT i.id,c.chain_id,c.block_number,c.block_hash "
                "FROM evm_contracts c JOIN evm_intents i USING(tx_hash) WHERE i.chain_id=? AND c.chain_id=i.chain_id",
                {c.chainId});
            sql(c.db,
                "INSERT OR IGNORE INTO evm_recovery(chain_id,id) SELECT i.chain_id,i.id FROM evm_intents i "
                "LEFT JOIN evm_outcomes o USING(id) WHERE i.chain_id=? AND i.tx_hash IS NOT NULL AND o.id IS NULL",
                {c.chainId});
        });
}

void rememberCompilation(Context& c, const J& artifact)
{
    atomic(c.db, [&]
    {
        sql(c.db,
            "INSERT OR IGNORE INTO evm_compilations VALUES(?,?,?,?,?)",
            {tx::checkedHash(artifact.at("artifact_hash")),
             artifact.at("compiler"),
             hashHex(artifact.at("bytecode")),
             tx::digest(artifact.at("abi")),
             hashHex(artifact.at("runtime_template"))});
        const auto licenses = artifact.value("source_licenses", J::object());
        const auto units = artifact.value("metadata_source_hashes", J::object());
        for (const auto& [unit, hash] : units.items())
            sql(c.db, "INSERT OR IGNORE INTO evm_source_units VALUES(?,?,?)",
                {tx::checkedHash(artifact.at("artifact_hash")), tx::checkedHash(hash),
                 licenses.contains(unit) ? licenses.at(unit) : J(nullptr)});
    });
}

J deployment(Context& c, const string& target)
{
    auto found = row(c.db,
                     "SELECT c.*, p.detail AS provenance FROM evm_contracts c "
                     "LEFT JOIN evm_provenance p USING(tx_hash) WHERE c.chain_id=? AND c.address=?",
                     {c.chainId, address(target)});
    if (found.is_null()) fail(404, "No deployment here. Provide the ABI for a direct call.", "unknown_contract");
    for (string field : {"abi", "dependencies", "provenance"})
    {
        if (found[field].is_null())
            found.erase(field);
        else
            found[field] = J::parse(found[field].get_ref<const string&>());
    }
    return found;
}

namespace tx
{
int64_t now()
{
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

namespace
{
// Array-index keys precede ordinary properties in JSON.stringify. UTF-16
// places supplementary characters before U+E000 through U+FFFF.
std::pair<uint32_t, string> propertyOrder(const string& key)
{
    uint32_t index = 0;
    auto [end, ec] = std::from_chars(key.data(), key.data() + key.size(), index);
    if (ec == std::errc {} && end == key.data() + key.size() && index < UINT32_MAX && std::to_string(index) == key)
        return {index, {}};
    string order = key;
    for (char& ch : order)
        if (ch == '\xee' || ch == '\xef') ch = ch == '\xee' ? '\xfe' : '\xff';
    return {UINT32_MAX, std::move(order)};
}

void canonicalJSON(const J& value, string& out, unsigned depth)
{
    check(depth <= 128, "Excessive argument nesting");
    if (value.is_array() || value.is_object())
    {
        bool object = value.is_object();
        out += object ? '{' : '[';
        size_t count = 0;
        if (object)
        {
            std::vector<std::pair<std::pair<uint32_t, string>, J::const_iterator>> order;
            order.reserve(value.size());
            for (auto it = value.begin(); it != value.end(); ++it)
                order.emplace_back(propertyOrder(it.key()), it);
            std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            for (const auto& entry : order)
            {
                if (count++) out += ',';
                out += J(entry.second.key()).dump();
                out += ':';
                canonicalJSON(*entry.second, out, depth + 1);
            }
        }
        else
            for (const auto& child : value)
            {
                if (count++) out += ',';
                canonicalJSON(child, out, depth + 1);
            }
        out += object ? '}' : ']';
    }
    else if (value.is_number_float() && std::abs(value.get<double>()) <= 9007199254740991. &&
             std::trunc(value.get<double>()) == value.get<double>())
        out += std::to_string(value.get<int64_t>());
    else
        out += value.dump();
}
} // namespace

string digest(const J& value)
{
    string canonical;
    canonicalJSON(value, canonical, 0);
    unsigned char result[SHA256_DIGEST_LENGTH];
    if (!SHA256(reinterpret_cast<const unsigned char*>(canonical.data()), canonical.size(), result))
        throw std::runtime_error("Cannot hash canonical request");
    return hex({reinterpret_cast<const char*>(result), sizeof(result)});
}

string checkedHash(const J& value)
{
    check(value.is_string() && value.get_ref<const string&>().size() == 66, "Invalid hash");
    return bytes(value, 32);
}

string findKey(Context& c, const string& key, const string& fingerprint)
{
    check(key.size() >= 8 && key.size() <= 128 &&
              key.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._:-") ==
                  string::npos,
          "Invalid idempotency_key");
    auto found =
        row(c.db, "SELECT digest,id FROM evm_request_keys WHERE chain_id=? AND request_key=?", {c.chainId, key});
    if (found.is_null()) return "";
    if (!fingerprint.empty() && found.at("digest").get<string>() != fingerprint)
        fail(409, "Idempotency key already refers to another request", "idempotency_conflict");
    return found.at("id");
}

J intent(Context& c, const string& id)
{
    auto result = row(c.db, "SELECT * FROM evm_intents WHERE id=? AND chain_id=?", {checkedHash(id), c.chainId});
    if (result.is_null()) fail(404, "No prepared intent", "unknown_intent");
    result.update(J::parse(result.at("payload").get_ref<const string&>()));
    result.erase("payload");
    return result;
}

J status(Context& c, const J& item)
{
    const auto& id = item.at("id");
    const auto& trans = item.at("transaction");
    const auto& expiry = item.at("expires_at");
    auto outcome = row(c.db, "SELECT state,result FROM evm_outcomes WHERE id=?", {id});
    auto attempts = row(c.db, "SELECT count(*) AS n FROM evm_attempts WHERE id=?", {id});
    string state =
        outcome.is_null() ? (item.at("tx_hash").is_null() ? "prepared" : "unknown") : outcome.at("state").get<string>();
    if (state == "prepared" && expiry <= now()) state = "expired";
    J proposal = {{"id", id},
                  {"expires_at", expiry},
                  {"transaction", trans},
                  {"max_cost", uintAddMul(trans.at("value"), trans.at("gas_limit"), trans.at("max_fee_per_gas"))}};
    J result = {
        {"id", id}, {"chain_id", c.chainId}, {"proposal", proposal}, {"status", state}, {"attempts", attempts.at("n")}};
    if (!item.at("tx_hash").is_null()) result["tx_hash"] = item.at("tx_hash");
    if (!outcome.is_null() && !outcome.at("result").is_null())
        result["confirmation"] = J::parse(outcome.at("result").get_ref<const string&>());
    return result;
}

J checkpoint(Context& c)
{
    return row(c.db,
               "SELECT revision,verified,block_number AS number,block_hash AS hash FROM evm_anchor_revision "
               "LEFT JOIN evm_anchors USING(chain_id) WHERE chain_id=? ORDER BY block_number DESC LIMIT 1",
               {c.chainId});
}

void certify(Context& c)
{
    sql(c.db, "UPDATE evm_anchor_revision SET verified=revision WHERE chain_id=?", {c.chainId});
}

void bindHash(Context& c, const string& id, const string& hash)
{
    try
    {
        sql(c.db,
            "UPDATE evm_intents SET tx_hash=? WHERE id=? AND chain_id=? AND (tx_hash IS NULL OR tx_hash=?)",
            {hash, id, c.chainId, hash});
        if (sqlite3_changes(c.db)) return;
    }
    catch (const Error& e)
    {
        if (e.code != "conflict") throw;
    }
    fail(409, "Transaction or intent is already assigned", "intent_conflict");
}

void anchor(Context& c, const string& id, const J& block)
{
    sql(c.db,
        "INSERT INTO evm_anchors VALUES(?,?,?,?) ON CONFLICT(id) DO UPDATE SET "
        "block_number=excluded.block_number,block_hash=excluded.block_hash "
        "WHERE block_number<>excluded.block_number OR block_hash<>excluded.block_hash",
        {id, c.chainId, block.at("number"), block.at("hash")});
}

void store(Context& c, const string& id, const string& state, const J& result, bool retry)
{
    sql(c.db,
        "INSERT INTO evm_outcomes VALUES(?,?,?,unixepoch()) ON CONFLICT(id) DO UPDATE SET "
        "state=excluded.state,result=excluded.result,updated_at=excluded.updated_at",
        {id, state, result});
    if (state == "mined" || state == "reverted")
        anchor(c, id, {{"number", result.at("block_number")}, {"hash", result.at("block_hash")}});
    else if (state != "replaced")
        sql(c.db, "DELETE FROM evm_anchors WHERE id=?", {id});
    if (retry)
        sql(c.db, "INSERT OR IGNORE INTO evm_recovery(chain_id,id) VALUES (?,?)", {c.chainId, id});
    else
        sql(c.db, "DELETE FROM evm_recovery WHERE id=?", {id});
}

// Commit an unknown outcome before crossing the RPC boundary. Recovery
// can look up the hash but cannot replay a signature from this database.
int64_t claim(Context& c, const string& id, const string& hash, int64_t retry)
{
    auto attempt = row(c.db, "SELECT * FROM evm_attempts WHERE id=? ORDER BY ordinal DESC LIMIT 1", {id});
    auto outcome = row(c.db, "SELECT state FROM evm_outcomes WHERE id=?", {id});
    int64_t ordinal = attempt.is_null() ? 0 : attempt.at("ordinal").get<int64_t>();
    if (retry)
    {
        if (retry != ordinal || attempt.at("tx_hash").get<string>() != hash || outcome.is_null() ||
            outcome.at("state") != "unknown")
            fail(409, "Retry requires the exact latest unknown attempt", "retry_conflict");
    }
    else if ((!attempt.is_null() || !outcome.is_null()) &&
             !(attempt["outcome"] == "rejected" && outcome["state"] == "prepared"))
        fail(409, "Already submitted. Check status and confirm this exact hash.", "submission_recorded");
    sql(c.db, "INSERT INTO evm_attempts VALUES(?,?,?,unixepoch(),'unknown')", {id, ++ordinal, hash});
    store(c, id, "unknown", nullptr, true);
    return ordinal;
}
} // namespace tx
} // namespace dcn::contracts
