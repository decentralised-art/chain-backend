#include "event_index.hpp"

#include "decoded_event.hpp"
#include "hex.hpp"
#include "history_internal.hpp"
#include "sqlite/statement.hpp"
#include "tx_internal.hpp"
#include "utils.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <tuple>
#include <vector>

namespace dcn::contracts
{
namespace
{
using execution::hexData;
using events::RawChainLog;

constexpr auto eventSchema = R"SQL(
CREATE TABLE IF NOT EXISTS event_state(
  id INTEGER PRIMARY KEY CHECK(id=1), chain_id INTEGER NOT NULL, genesis TEXT NOT NULL,
  start INTEGER NOT NULL, tip INTEGER NOT NULL, finalized INTEGER NOT NULL, revision INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS event_blocks(
  height INTEGER PRIMARY KEY, hash TEXT NOT NULL, parent TEXT NOT NULL, ts INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS event_logs(
  height INTEGER NOT NULL REFERENCES event_blocks(height) ON DELETE CASCADE,
  idx INTEGER NOT NULL, tx_pos INTEGER NOT NULL, tx_hash TEXT NOT NULL,
  address TEXT NOT NULL, topic0 TEXT, topics TEXT NOT NULL, data TEXT NOT NULL,
  PRIMARY KEY(height,idx)
) WITHOUT ROWID;
CREATE INDEX IF NOT EXISTS event_by_address ON event_logs(address,height,idx);
CREATE INDEX IF NOT EXISTS event_by_topic ON event_logs(topic0,height,idx);
CREATE INDEX IF NOT EXISTS event_by_transaction ON event_logs(tx_hash,height,idx);
)SQL";

J checkpoint(Context& c)
{
    J state = row(c.db, "SELECT * FROM event_state WHERE id=1");
    if (state.is_null() || state.at("chain_id") != c.chainId || state.at("genesis") != c.genesisHash ||
        state.at("start") != c.startBlock)
        fail(409, "Event index belongs to a different chain, genesis or starting block", "index_identity");
    return state;
}

void valid(bool ok, const char* message)
{
    if (!ok) fail(502, message, "bad_rpc_data");
}

std::string storedHash(Context& c, int64_t height)
{
    auto stored = row(c.db, "SELECT hash FROM event_blocks WHERE height=?", {height});
    if (stored.is_null()) fail(409, "Missing retained event checkpoint", "missing_anchor");
    return stored.at("hash");
}

// An unfiltered range includes every log in each block. Validate global log positions,
// transaction membership and the block bloom, including on an empty response.
struct EventBlock
{
    int64_t height, ts;
    std::string hash, parent;
    J transactions;
    std::string bloom;
};

EventBlock eventBlock(const Rpc& rpc, const J& tag)
{
    J b = rpc("eth_getBlockByNumber",
              J::array({tag.is_number_integer() ? J(quantity(tag.get<uint64_t>())) : tag, false}));
    valid(b.is_object() && hexData(b.at("hash"), 32) && hexData(b.at("parentHash"), 32) &&
              b.at("transactions").is_array() && (!b.contains("logsBloom") || hexData(b.at("logsBloom"), 256)),
          "Invalid event block");
    const auto height = static_cast<int64_t>(number(b.at("number")));
    valid(!tag.is_number_integer() || height == tag, "Unexpected event block height");
    return {height,
            static_cast<int64_t>(number(b.at("timestamp"))),
            lower(b.at("hash")),
            lower(b.at("parentHash")),
            std::move(b.at("transactions")),
            lower(b.value("logsBloom", ""))};
}

void addToBloom(std::array<uint8_t, 256>& bloom, const std::string& value)
{
    const auto digest = hashHex(value);
    for (int i = 2; i < 14; i += 4)
    {
        unsigned index = 0;
        std::from_chars(digest.data() + i, digest.data() + i + 4, index, 16);
        index &= 2047;
        bloom[255 - index / 8] |= static_cast<uint8_t>(1u << (index % 8));
    }
}

void verifyEvents(const std::vector<EventBlock>& blocks, const std::vector<RawChainLog>& logs)
{
    auto it = logs.begin();
    for (const auto& block : blocks)
    {
        int64_t next = 0, lastTx = -1;
        std::array<uint8_t, 256> bloom {};
        for (; it != logs.end() && it->block_number == block.height; ++it)
        {
            valid(it->block_hash == block.hash && it->log_index == next++ && it->tx_index >= lastTx &&
                      static_cast<size_t>(it->tx_index) < block.transactions.size() &&
                      it->tx_hash == lower(block.transactions.at(static_cast<size_t>(it->tx_index))),
                  "Missing, duplicate or noncanonical event");
            lastTx = it->tx_index;
            if (!block.bloom.empty())
            {
                addToBloom(bloom, it->address);
                for (const auto& topic : it->topics)
                    if (topic) addToBloom(bloom, *topic);
            }
        }
        valid(block.bloom.empty() || chain::bytesToHex(bloom) == block.bloom, "Events disagree with block logs bloom");
    }
    valid(it == logs.end(), "Event outside the requested range");
}

std::vector<RawChainLog> normalizeEvents(Context& c, const J& batch)
{
    valid(batch.is_array(), "Expected an array of event logs");
    std::vector<RawChainLog> logs;
    logs.reserve(batch.size());
    const auto ns = "eip155:" + std::to_string(c.chainId);
    const auto seen = utils::nowMs();
    for (const auto& value : batch)
    {
        valid(value.is_object() && hexData(value.at("address"), 20) && hexData(value.at("transactionHash"), 32) &&
                  hexData(value.at("blockHash"), 32) && hexData(value.at("data")) &&
                  (!value.contains("removed") || value.at("removed") == false),
              "Invalid or removed event");
        const auto& topics = value.at("topics");
        valid(topics.is_array() && topics.size() <= 4, "Invalid topic list");
        for (const auto& topic : topics) valid(hexData(topic, 32), "Invalid event topic");
        auto parsed = parse::parseRawLog(value, seen, static_cast<uint64_t>(c.chainId), ns + ":events", ns);
        valid(parsed.has_value() && parsed->block_number == static_cast<int64_t>(number(value.at("blockNumber"))) &&
                  parsed->tx_index == static_cast<int64_t>(number(value.at("transactionIndex"))) &&
                  parsed->log_index == static_cast<int64_t>(number(value.at("logIndex"))),
              "Malformed event log");
        logs.push_back(std::move(*parsed));
    }
    std::ranges::sort(logs, [](const auto& l, const auto& r)
                      { return std::tie(l.block_number, l.log_index) < std::tie(r.block_number, r.log_index); });
    return logs;
}

struct EventBatch
{
    std::vector<EventBlock> blocks;
    std::vector<RawChainLog> logs;
};

EventBatch fetchBatch(Context& c, const EventBlock& head, int64_t first, int64_t last)
{
    EventBatch batch;
    // Pin the end before and after the query. A provider limit shortens the committed
    // prefix, never the number of records accepted from a single block.
    while (true)
    {
        auto end = last == head.height ? head : eventBlock(c.rpc, last);
        try
        {
            const J filter = {{"fromBlock", quantity(first)}, {"toBlock", quantity(last)}};
            auto result = c.rpc("eth_getLogs", J::array({filter}));
            if (result.size() > 100000) fail(502, "Event batch too large", "too_large");
            batch.logs = normalizeEvents(c, result);
        }
        catch (const Error& e)
        {
            if (e.status == 429) throw;
            const auto msg = lower(e.what());
            const bool narrow = (e.rpcCode == -32701 && msg.contains("specify an address")) ||
                                e.code == "too_large" || e.rpcCode == -32005 || msg.contains("block range") ||
                                msg.contains("too many logs") || msg.contains("too many results") ||
                                (msg.contains("more than ") && msg.contains("results"));
            if (first == last || !narrow) throw;
            last = first + (last - first) / 2;
            continue;
        }
        for (auto h = first; h < last; ++h) batch.blocks.push_back(eventBlock(c.rpc, h));
        batch.blocks.push_back(std::move(end));
        break;
    }
    auto previous = first == c.startBlock ? batch.blocks.front().parent : storedHash(c, first - 1);
    for (const auto& block : batch.blocks)
    {
        if (block.parent != previous || (block.height == 0 && block.hash != c.genesisHash))
            fail(409, "Event blocks do not extend the canonical prefix", "reorg");
        previous = block.hash;
    }
    verifyEvents(batch.blocks, batch.logs);
    return batch;
}

int64_t ancestor(Context& c, int64_t tip, int64_t finalized, const EventBlock& head)
{
    if (tip < c.startBlock) return tip;
    if (head.height < tip) fail(503, "Event provider behind indexed tip", "provider_behind");
    const auto matches = [&](int64_t n)
    {
        const auto hash = storedHash(c, n);
        if (head.height == n) return hash == head.hash;
        if (head.height == n + 1) return hash == head.parent;
        return header(c.rpc, n).at("hash") == hash;
    };
    if (matches(tip)) return tip;

    // Canonical prefixes are contiguous, so find their last common height by bisection.
    // The finalized checkpoint is retained even if the configured history is shorter.
    if (finalized >= c.startBlock && !matches(finalized))
        fail(409, "Finalized event anchor changed", "finality_conflict");
    int64_t lo = std::max(c.startBlock - 1, finalized), hi = tip;
    while (hi - lo > 1)
    {
        const auto mid = lo + (hi - lo) / 2;
        if (matches(mid))
            lo = mid;
        else
            hi = mid;
    }
    return lo;
}

int64_t finality(Context& c, const EventBlock& head, const EventBatch& batch, int64_t last)
{
    const auto cap = head.height - c.confirmations;
    if (cap < c.startBlock) return -1;
    J tag;
    try
    {
        tag = c.rpc("eth_getBlockByNumber", J::array({"finalized", false}));
    }
    catch (const Error& e)
    {
        // A node that has not caught up can return a null header or a generic server
        // error. Only an explicit rejection of the tag permits depth-based finality.
        const auto msg = lower(e.what());
        const bool unsupported = e.rpcCode == -32601 || e.rpcCode == -32602 ||
                                 (e.rpcCode == -32000 && msg.contains("finalized") &&
                                  (msg.contains("unsupported") || msg.contains("not supported")));
        if (!unsupported) throw;
        return c.confirmations ? std::min(cap, last) : -1;
    }
    if (tag.is_null()) return -1;
    valid(tag.is_object() && hexData(tag.at("hash"), 32), "Malformed finalized event header");
    const auto n = static_cast<int64_t>(number(tag.at("number")));
    // A faster primary can finalize the direct child of the common head.
    // Require that link and still cap promotion at the agreed confirmation depth.
    if (n > head.height &&
        (!c.reference || !compatibleHeadHeights(c, n, head.height) || !tag.contains("parentHash") ||
         !hexData(tag.at("parentHash"), 32) || lower(tag.at("parentHash")) != head.hash))
        fail(409, "Finalized height beyond event snapshot", "reorg");
    if (n < c.startBlock) return -1;
    std::string expected;
    if (n == head.height)
        expected = head.hash;
    else if (!batch.blocks.empty() && n >= batch.blocks.front().height && n <= last)
        expected = batch.blocks.at(static_cast<size_t>(n - batch.blocks.front().height)).hash;
    else if (n > last)
        expected = header(c.rpc, n).at("hash");
    else
    {
        const auto retained = row(c.db, "SELECT hash FROM event_blocks WHERE height=?", {n});
        if (retained.is_null()) return -1;
        expected = retained.at("hash");
    }
    if (lower(tag.at("hash")) != expected) fail(409, "Finalized header disagrees with event chain", "finality_conflict");
    return std::min({n, cap, last});
}

void writeEvents(sqlite3* db, const EventBatch& batch)
{
    for (const auto& b : batch.blocks)
        sql(db, "INSERT INTO event_blocks(height,hash,parent,ts) VALUES(?,?,?,?)", {b.height, b.hash, b.parent, b.ts});

    storage::sqlite::Statement insert(db,
        "INSERT INTO event_logs(height,idx,tx_pos,tx_hash,address,topic0,topics,data) VALUES(?,?,?,?,?,?,?,?)");
    sqlite3_stmt* stmt = insert.get();
    auto bind = [&](int pos, const std::string& value)
    {
        if (sqlite3_bind_text(stmt, pos, value.c_str(), static_cast<int>(value.size()), SQLITE_TRANSIENT) != SQLITE_OK)
            throw std::runtime_error(sqlite3_errmsg(db));
    };
    for (const auto& log : batch.logs)
    {
        if (sqlite3_bind_int64(stmt, 1, log.block_number) != SQLITE_OK ||
            sqlite3_bind_int64(stmt, 2, log.log_index) != SQLITE_OK ||
            sqlite3_bind_int64(stmt, 3, log.tx_index) != SQLITE_OK)
            throw std::runtime_error(sqlite3_errmsg(db));
        bind(4, log.tx_hash);
        bind(5, log.address);
        if (log.topics.front()) bind(6, *log.topics.front());
        J topics = J::array();
        for (const auto& topic : log.topics)
            if (topic) topics.push_back(*topic);
        bind(7, topics.dump());
        bind(8, log.data_hex);
        if (insert.step() != SQLITE_DONE) throw std::runtime_error(sqlite3_errmsg(db));
        insert.reset();
    }
}
} // namespace

void initEventIndex(Context& c)
{
    check(c.startBlock >= 0 && c.startBlock <= execution::safeInteger && hexData(c.genesisHash, 32),
          "Expected a starting block and genesis hash");
    sql(c.db, "PRAGMA foreign_keys=ON");
    atomic(c.db, [&]
    {
        sql(c.db, eventSchema);
        sql(c.db, "INSERT OR IGNORE INTO event_state(id,chain_id,genesis,start,tip,finalized,revision) "
                  "VALUES(1,?,?,?,?,-1,0)", {c.chainId, c.genesisHash, c.startBlock, c.startBlock - 1});
        const auto state = checkpoint(c);
        auto bounds = row(c.db, "SELECT min(height) lo,max(height) hi,count(*) n FROM event_blocks");
        const int64_t tip = state.at("tip"), finalized = state.at("finalized");
        if (tip < c.startBlock - 1 || tip > execution::safeInteger || finalized > tip ||
            (finalized != -1 && finalized < c.startBlock) ||
            (tip < c.startBlock ? !bounds.at("hi").is_null() : bounds.at("hi") != tip) ||
            (!bounds.at("lo").is_null() && (bounds.at("lo") < c.startBlock ||
                                           bounds.at("lo") > std::max(c.startBlock, finalized) ||
                                           bounds.at("n") != tip - bounds.at("lo").get<int64_t>() + 1)))
            fail(409, "Inconsistent event checkpoint", "missing_anchor");
    });
}

J syncEventIndex(Context& c, int64_t maxBlocks, int64_t keepBlocks)
try
{
    check(maxBlocks >= 1 && maxBlocks <= 128 && keepBlocks >= 0, "Invalid event index limits");
    const auto state = checkpoint(c);
    const int64_t previous = state.at("tip"), finalized = state.at("finalized");
    // Read through the common observed head. A later "latest" sample could
    // advance beyond what the control node can validate before this commit.
    uint64_t common = 0;
    tx::verifyChain(c, false, c.reference ? &common : nullptr);
    const auto head = eventBlock(c.rpc, c.reference ? J(common) : J("latest"));
    const auto shared = ancestor(c, previous, finalized, head);
    const auto first = shared + 1;
    EventBatch batch;
    if (first <= head.height) batch = fetchBatch(c, head, first, std::min(head.height, shared + maxBlocks));
    const auto last = batch.blocks.empty() ? shared : batch.blocks.back().height;
    const auto sealed = last < c.startBlock ? finalized : std::max(finalized, finality(c, head, batch, last));
    const bool rollback = shared < previous;
    const auto floor = keepBlocks ? std::min(sealed, last - keepBlocks + 1) : -1;
    const bool prune = floor > c.startBlock &&
                       (first < floor ||
                        !row(c.db, "SELECT 1 FROM event_blocks WHERE height<? LIMIT 1", {floor}).is_null());
    if (rollback || !batch.blocks.empty() || sealed > finalized || prune)
    {
        // Pin the anchor and transaction order across the RPC reads, even for an empty batch.
        const auto& expected = batch.blocks.empty() ? head : batch.blocks.back();
        const auto matches = [&](const Rpc& node)
        {
            const auto checked = eventBlock(node, last);
            return checked.hash == expected.hash &&
                   std::ranges::equal(checked.transactions, expected.transactions, [](const J& a, const J& b)
                   {
                       return hexData(a, 32) && hexData(b, 32) && lower(a) == lower(b);
                   });
        };
        if (!matches(c.rpc)) fail(409, "Event range changed during read", "reorg");
        if (c.reference && !matches(c.reference))
            fail(503, "Event range disagrees with control node", "provider_disagreement");
        atomic(c.db, [&]
        {
            if (checkpoint(c) != state) fail(409, "Event index moved during synchronization", "index_busy");
            if (rollback) sql(c.db, "DELETE FROM event_blocks WHERE height>?", {shared});
            writeEvents(c.db, batch);
            if (prune) sql(c.db, "DELETE FROM event_blocks WHERE height<?", {floor});
            sql(c.db, "UPDATE event_state SET tip=?,finalized=?,revision=revision+? WHERE id=1",
                {last, sealed, rollback ? 1 : 0});
        });
    }
    return {{"more", last < head.height},
            {"indexed", batch.blocks.size()},
            {"logs", batch.logs.size()},
            {"rolled_back", previous - shared},
            {"tip", last},
            {"head", head.height},
            {"finalized", sealed}};
}
catch (const J::exception&)
{
    fail(502, "Malformed event data from node", "bad_rpc_data");
}
} // namespace dcn::contracts
