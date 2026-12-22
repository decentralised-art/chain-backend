#include "quality.hpp"

#include <set>

namespace dcn::contracts
{
void initQuality(Context& c)
{
    sql(c.db, R"SQL(
        CREATE TABLE IF NOT EXISTS evm_proxy_samples(
            chain_id INTEGER NOT NULL, height INTEGER NOT NULL, hash TEXT NOT NULL, address TEXT NOT NULL,
            recorded_at INTEGER NOT NULL, sample TEXT NOT NULL, PRIMARY KEY(chain_id,address,height));
        CREATE INDEX IF NOT EXISTS evm_proxy_height ON evm_proxy_samples(chain_id,height,hash);
        CREATE TABLE IF NOT EXISTS evm_sample_links(
            chain_id INTEGER NOT NULL, height INTEGER NOT NULL, address TEXT NOT NULL,
            target TEXT NOT NULL, kind TEXT NOT NULL, source TEXT NOT NULL,
            PRIMARY KEY(chain_id,address,height,target,kind),
            FOREIGN KEY(chain_id,address,height) REFERENCES evm_proxy_samples(chain_id,address,height) ON DELETE CASCADE
        ) WITHOUT ROWID;
        CREATE INDEX IF NOT EXISTS evm_sample_reverse ON evm_sample_links(chain_id,target,height,address);
    )SQL");
}

void saveProxy(Context& c, const J& sample)
{
    if (sample.is_null()) return;
    auto body = sample;
    body.erase("links");
    const auto& address = sample.at("address");
    const auto& height = sample.at("block_number");
    const auto previous = row(c.db, "SELECT sample FROM evm_proxy_samples WHERE chain_id=? AND address=? AND height=?",
                              {c.chainId, address, height});
    if (!previous.is_null() && previous.at("sample") != body.dump())
        fail(409, "Conflicting proxy observations at the same block", "evidence_conflict");
    sql(c.db, "INSERT OR REPLACE INTO evm_proxy_samples VALUES(?,?,?,?,unixepoch(),?)",
        {c.chainId, height, sample.at("block_hash"), address, body});
    for (const auto& link : sample.at("links"))
        sql(c.db, "INSERT INTO evm_sample_links VALUES(?,?,?,?,?,?)",
            {c.chainId, height, address, link.at("to"), link.at("kind"), link.at("source")});
    // Bound historical storage even if a single trace scope is reused for many targets.
    sql(c.db, "DELETE FROM evm_proxy_samples WHERE rowid IN (SELECT rowid FROM evm_proxy_samples "
              "WHERE chain_id=? ORDER BY rowid DESC LIMIT -1 OFFSET 8192)", {c.chainId});
}

namespace
{
bool exists(Context& c, const std::string& table)
{
    return !row(c.db, "SELECT 1 FROM sqlite_schema WHERE name=? AND type='table'", {table}).is_null();
}

void appendLinks(J& result, J links)
{
    auto& edges = result.at("static_edges");
    for (auto& link : links)
    {
        if (edges.size() >= 512)
        {
            result["truncated"] = true;
            break;
        }
        edges.push_back(std::move(link));
    }
}

void timeline(Context& c, J& result, const std::string& root, int64_t first, int64_t last)
{
    J previous;
    for (const auto& point : rows(c.db, "SELECT sample,recorded_at FROM evm_proxy_samples WHERE chain_id=? "
                                     "AND address=? AND height BETWEEN ? AND ? ORDER BY height",
                                  {c.chainId, root, first, last}))
    {
        auto body = J::parse(point.at("sample").get_ref<const std::string&>());
        body["recorded_at"] = point.at("recorded_at");
        body["changed"] = nullptr;
        if (body.at("truncated") == true) result["truncated"] = true;
        body.erase("truncated");
        if (body.at("implementation").is_null())
            previous = nullptr;
        else
        {
            auto version = J::array({body.at("kind"), body.at("beacon"), body.at("implementation"),
                                     body.at("implementation_code_hash"), body.at("code_hash")});
            if (!previous.is_null()) body["changed"] = previous != version;
            previous = std::move(version);
        }
        result.at("proxy_history").push_back(std::move(body));
    }
}
} // namespace

J readQuality(Context& c, const std::string& root, const std::string& direction, int64_t first, int64_t last)
{
    J result = {{"from_block", first}, {"to_block", last}, {"covered_blocks", 0}, {"dual_blocks", 0},
                {"last_checked_at", nullptr}, {"first_checked_at", nullptr}, {"missing_ranges", J::array()},
                {"proxy_history", J::array()}, {"static_edges", J::array()}, {"sources", J::array()}, {"truncated", false}};
    if (exists(c, "evm_proxy_samples"))
    {
        timeline(c, result, root, first, last);
        std::string stmt = R"SQL(SELECT l.address AS "from",l.target AS "to",l.kind,l.source,
            l.height AS block_number,s.hash AS block_hash
            FROM evm_sample_links l JOIN evm_proxy_samples s USING(chain_id,address,height)
            WHERE l.chain_id=? AND )SQL";
        stmt += direction == "in" ? "l.target" : "l.address";
        stmt += "=? AND l.height BETWEEN ? AND ? ORDER BY l.height,l.address,l.target,l.kind LIMIT 513";
        appendLinks(result, rows(c.db, stmt, {c.chainId, root, first, last}));
    }
    if (exists(c, "evm_dependency_edges"))
    {
        // Declared roles and watches remain explicitly attributed to their own index.
        // Do not turn an open watch into a claim of coverage up to the query end.
        std::string stmt = R"SQL(SELECT owner AS "from",target AS "to",role AS kind,
            'catalogue:'||evidence AS source,start_block AS block_number,block_hash,end_block
            FROM evm_dependency_edges WHERE chain_id=? AND )SQL";
        stmt += direction == "in" ? "target" : "owner";
        stmt += "=? AND target IS NOT NULL AND start_block<=? AND (end_block IS NULL OR end_block>?) "
                "ORDER BY start_block,sequence,owner,role LIMIT 513";
        appendLinks(result, rows(c.db, stmt, {c.chainId, root, last, first}));
    }
    return result;
}

void addSources(Context& c, J& result)
{
    auto& quality = result.at("quality");
    const auto& root = result.at("address");
    J targets = J::array({root});
    std::set<std::string> seen {root.get<std::string>()};
    const auto add = [&](const J& addr)
    {
        if (addr.is_string() && seen.insert(addr.get<std::string>()).second)
        {
            if (targets.size() < 256) targets.push_back(addr);
            else quality["truncated"] = true;
        }
    };
    for (const auto& point : quality.at("proxy_history")) add(point.at("implementation"));
    for (const auto& list : {&result.at("edges"), &quality.at("static_edges")})
        for (const auto& edge : *list)
        {
            add(edge.at("from"));
            add(edge.at("to"));
        }
    auto& sources = quality.at("sources");
    if (exists(c, "evm_source_units"))
    {
        // Resolve hashes only through an actual local compilation bound to a deployment.
        // No source paths or contents are exposed to graph readers.
        sources = rows(c.db, R"SQL(
          SELECT t.value AS address,CASE WHEN u.source_hash IS NULL THEN 'unknown' ELSE 'solc_metadata' END AS origin,
                 u.source_hash,u.license,u.artifact_hash
          FROM json_each(?) t LEFT JOIN evm_contracts d ON d.chain_id=? AND d.address=t.value AND d.block_number<=?
          LEFT JOIN evm_provenance p ON p.tx_hash=d.tx_hash AND p.detail->>'$.artifact_status'='compiled'
          LEFT JOIN evm_source_units u ON u.artifact_hash=p.detail->>'$.artifact_hash'
          ORDER BY t.key,u.source_hash LIMIT 257
        )SQL", {targets, c.chainId, result.at("to_block")});
        if (sources.size() > 256)
        {
            quality["truncated"] = true;
            sources.erase(256);
        }
        for (auto& src : sources)
            if (src.at("artifact_hash").is_null()) src.erase("artifact_hash");
    }
    else
        for (const auto& target : targets)
            sources.push_back({{"address", target}, {"origin", "unknown"}, {"license", nullptr}, {"source_hash", nullptr}});
}
} // namespace dcn::contracts
