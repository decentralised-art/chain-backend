#include "graph_internal.hpp"
#include "tx_abi.hpp"

#include <map>

namespace dcn::contracts
{
using namespace graph_detail;

J graph_detail::readAnchor(Context& c)
{
    return row(
        c.db, "SELECT height AS number, hash FROM evm_graph_tip WHERE chain_id=? AND hash IS NOT NULL", {c.chainId});
}

std::string graph_detail::blockHash(Context& c, int64_t height)
{
    const J hash = header(c.rpc, height).at("hash");
    if (c.reference && header(c.reference, height).at("hash") != hash)
        fail(409, "Nodes disagree about the graph block", "reference_mismatch");
    return hash;
}

void graph_detail::record(Context& c,
                          const J& watch,
                          const J& target,
                          const std::string& evidence,
                          int64_t height,
                          const J& hash,
                          const J& txHash,
                          int64_t sequence)
{
    const auto& owner = watch.at("owner");
    const auto& role = watch.at("role");
    const auto current = row(c.db,
                             R"(SELECT target,evidence FROM evm_dependency_edges
        WHERE chain_id=? AND owner=? AND role=? AND end_block IS NULL)",
                             {c.chainId, owner, role});
    const J next = target == zeroAddress ? J(nullptr) : target;
    if (!current.is_null())
    {
        if (current.at("target") == next && (current.at("evidence") != "declared" || evidence == "declared")) return;
        sql(c.db,
            R"(UPDATE evm_dependency_edges SET end_block=?
            WHERE chain_id=? AND owner=? AND role=? AND end_block IS NULL)",
            {height, c.chainId, owner, role});
    }
    sql(c.db,
        R"(INSERT INTO evm_dependency_edges
        (chain_id,owner,role,target,evidence,start_block,block_hash,tx_hash,sequence,version)
        VALUES(?,?,?,?,?,?,?,?,?,?))",
        {c.chainId, owner, role, next, evidence, height, hash, txHash, sequence, watch.at("version")});
}

namespace
{
bool invalidate(Context& c, J& watch)
{
    bool changed = false;
    atomic(c.db,
           [&]
           {
               sql(c.db,
                   R"(UPDATE evm_dependency_watches SET cursor=NULL,cursor_hash=NULL,failure=1
             WHERE chain_id=? AND owner=? AND role=? AND start_hash=? AND version=? AND cursor IS ? AND cursor_hash IS ?)",
                   {c.chainId,
                    watch.at("owner"),
                    watch.at("role"),
                    watch.at("start_hash"),
                    watch.at("version"),
                    watch.at("cursor"),
                    watch.at("cursor_hash")});
               changed = sqlite3_changes(c.db) > 0;
               if (changed)
                   sql(c.db,
                       "DELETE FROM evm_dependency_edges WHERE chain_id=? AND owner=? AND role=? AND version=?",
                       {c.chainId, watch.at("owner"), watch.at("role"), watch.at("version")});
           });
    watch["cursor"] = nullptr;
    watch["cursor_hash"] = nullptr;
    return changed;
}

struct Evidence
{
    std::string address;
    J txHash;
};
using Samples = std::map<std::pair<int64_t, int64_t>, Evidence>;

class Scan
{
    Context& c;
    int64_t height;
    std::map<int64_t, std::string> hashes;

    const std::string& hashAt(int64_t n)
    {
        if (!hashes.contains(n)) hashes.emplace(n, blockHash(c, n));
        return hashes.at(n);
    }

    Samples events(const std::string& owner, const J& spec, int64_t first, int64_t& last)
    {
        const auto event = parseEvent(spec.at("event"));
        const auto topic = abiSelector(event);
        J logs;
        while (true)
        {
            // Pin even an empty log range. Reduce the prefix on a provider limit.
            hashAt(last);
            try
            {
                const J filter = {{"address", owner},
                                  {"topics", J::array({topic})},
                                  {"fromBlock", quantity(first)},
                                  {"toBlock", quantity(last)}};
                logs = c.rpc("eth_getLogs", J::array({filter}));
                requireRule(logs.is_array(), "Invalid logs");
                if (logs.size() > 4096) fail(413, "Excessive dependency logs", "too_large");
                break;
            }
            catch (const Error& e)
            {
                const auto msg = lower(e.what());
                const auto tooWide = e.code == "too_large" || e.rpcCode == -32005 || msg.contains("block range") ||
                                     msg.contains("too many logs") || msg.contains("too many results") ||
                                     (msg.contains("more than ") && msg.contains("results"));
                if (first == last || !tooWide) throw;
                last = first + (last - first) / 2;
            }
        }
        Samples result;
        for (const auto& log : logs)
        {
            const int64_t n = number(log.at("blockNumber")), sequence = number(log.at("logIndex"));
            requireRule(n >= first && n <= last && sequence < maxPosition && !log.value("removed", false) &&
                            hashValid(log.at("blockHash")) && hashValid(log.at("transactionHash")) &&
                            address(log.at("address")) == owner,
                        "Unexpected dependency log");
            requireRule(lower(log.at("blockHash")) == hashAt(n), "Noncanonical dependency log");
            const auto args = abiEvent(event, log.at("topics"), log.at("data"));
            const auto target = address(args.at(spec.at("fieldIndex").get<size_t>()));
            const auto& tx = log.at("transactionHash");
            auto [entry, inserted] = result.emplace(std::make_pair(n, sequence), Evidence {target, tx});
            requireRule(inserted || (entry->second.address == target && entry->second.txHash == tx),
                        "Conflicting duplicate dependency log");
        }
        return result;
    }

    void advance(J watch)
    {
        const auto& owner = watch.at("owner");
        const auto& role = watch.at("role");
        const int64_t start = watch.at("start_block");
        auto spec = J::parse(watch.at("spec").get<std::string>());
        if (height < start)
        {
            invalidate(c, watch);
            return;
        }
        if (!watch.at("cursor").is_null() &&
            (watch.at("cursor") > height || watch.at("cursor_hash") != hashAt(watch.at("cursor"))))
            if (!invalidate(c, watch)) return;

        const bool initial = watch.at("cursor").is_null();
        if (initial && lower(watch.at("start_hash")) != hashAt(start))
        {
            invalidate(c, watch);
            return;
        }
        if (!initial && watch.at("cursor") == height)
        {
            if (watch.at("failure") == 1)
                sql(c.db,
                    "UPDATE evm_dependency_watches SET failure=0 WHERE chain_id=? AND owner=? AND role=? AND version=?",
                    {c.chainId, owner, role, watch.at("version")});
            return;
        }

        const int64_t first = initial ? start : watch.at("cursor").get<int64_t>() + 1;
        const bool getter = spec.contains("selector"), dynamic = getter || spec.contains("event");
        int64_t last = dynamic ? std::min(height, first + (getter ? 31 : 255)) : height;
        Samples samples;
        if (spec.contains("event")) samples = events(owner, spec, first, last);
        const auto hash = hashAt(last);
        if (getter)
        {
            const J tx = {{"to", owner}, {"data", spec.at("selector")}, {"gas", quantity(100000)}};
            for (int64_t n = first; n <= last; ++n)
            {
                const J block = {{"number", n}, {"hash", hashAt(n)}};
                auto value = addressWord(pinned(c.rpc, "eth_call", J::array({tx}), block));
                requireRule(!value.empty(), "Invalid getter result");
                // Reconcile after all logs, including silent state changes between events.
                samples.emplace(std::make_pair(n, maxPosition), Evidence {value, nullptr});
            }
        }
        if (dynamic) requireRule(blockHash(c, last) == hash, "Confirmed block changed during sync");

        // Publish the cursor with all its evidence. The write lock never spans an RPC.
        atomic(c.db,
               [&]
               {
                   sql(c.db,
                       R"(UPDATE evm_dependency_watches SET cursor=?,cursor_hash=?,failure=0
                WHERE chain_id=? AND owner=? AND role=? AND start_hash=? AND version=? AND cursor IS ? AND cursor_hash IS ?)",
                       {last,
                        hash,
                        c.chainId,
                        owner,
                        role,
                        watch.at("start_hash"),
                        watch.at("version"),
                        watch.at("cursor"),
                        watch.at("cursor_hash")});
                   if (!sqlite3_changes(c.db)) return;
                   if (initial && !spec.at("initial").is_null())
                       record(c,
                              watch,
                              spec.at("initial"),
                              "declared",
                              start,
                              watch.at("start_hash"),
                              watch.at("tx_hash"),
                              -1);
                   for (const auto& [key, item] : samples)
                       record(c,
                              watch,
                              item.address,
                              item.txHash.is_null() ? "getter" : "event",
                              key.first,
                              hashes.at(key.first),
                              item.txHash,
                              key.second);
               });
    }

    void verifyPeriods()
    {
        auto periods = rows(c.db,
                            R"(SELECT owner,role,version,through,through_hash FROM evm_role_periods
            WHERE chain_id=? AND canonical=1 AND through IS NOT NULL AND end_block>start_block)",
                            {c.chainId});
        for (const auto& period : periods)
        {
            if (period.at("through") <= height && period.at("through_hash") == hashAt(period.at("through"))) continue;
            const auto key = J::array({c.chainId, period.at("owner"), period.at("role"), period.at("version")});
            atomic(
                c.db,
                [&]
                {
                    sql(c.db,
                        "UPDATE evm_role_periods SET canonical=0 WHERE chain_id=? AND owner=? AND role=? AND version=?",
                        key);
                    sql(c.db,
                        "DELETE FROM evm_dependency_edges WHERE chain_id=? AND owner=? AND role=? AND version=?",
                        key);
                });
        }
    }

public:
    Scan(Context& context, int64_t confirmed) : c(context), height(confirmed) { }

    void run(std::string owner)
    {
        const auto previous =
            row(c.db, "SELECT height AS number, hash FROM evm_graph_tip WHERE chain_id=?", {c.chainId});
        if (!previous.is_null() && previous.at("number") > height &&
            (c.reference || c.chainId != 31337 || header(c.rpc, "latest").at("number") != height))
            return;
        const auto anchor = hashAt(height);
        if (previous.is_null() || previous.at("hash").is_null() || previous.at("number") > height ||
            previous.at("hash") != hashAt(previous.at("number")))
        {
            owner.clear();
            verifyPeriods();
        }
        auto watches = rows(c.db,
                            R"(SELECT * FROM evm_dependency_watches w
            WHERE chain_id=? AND (?='' OR owner=?) AND NOT EXISTS
                (SELECT 1 FROM evm_disabled_roles d WHERE d.chain_id=w.chain_id AND d.owner=w.owner AND d.role=w.role)
            ORDER BY owner, role)",
                            {c.chainId, owner, owner});
        for (const auto& watch : watches)
        {
            try
            {
                advance(watch);
            }
            catch (const std::exception& ex)
            {
                // A local spending cap says nothing about the validity of this role.
                if (auto* e = dynamic_cast<const Error*>(&ex); e && e->code == "rpc_budget_exceeded") throw;
                sql(c.db,
                    R"(UPDATE evm_dependency_watches SET failure=1
                    WHERE chain_id=? AND owner=? AND role=? AND start_hash=? AND version=?)",
                    {c.chainId, watch.at("owner"), watch.at("role"), watch.at("start_hash"), watch.at("version")});
            }
        }
        sql(c.db,
            R"(INSERT INTO evm_graph_tip VALUES (?,?,?)
            ON CONFLICT(chain_id) DO UPDATE SET height=excluded.height,hash=excluded.hash
            WHERE evm_graph_tip.height IS ? AND evm_graph_tip.hash IS ?)",
            {c.chainId, height, anchor, field(previous, "number"), field(previous, "hash")});
    }
};
} // namespace

J syncGraph(Context& c, int64_t confirmed, const std::string& owner)
{
    requireRule(position(confirmed), "Invalid confirmed tip");
    Scan(c, confirmed).run(owner);
    return graphStatus(c);
}
} // namespace dcn::contracts
