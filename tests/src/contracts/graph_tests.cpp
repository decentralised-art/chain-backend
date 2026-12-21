#include "graph.hpp"
#include "tx.hpp"

#include <gtest/gtest.h>
#include <map>

namespace dcn::contracts
{
namespace
{
std::string valueHex(uint64_t value, size_t bytes = 32)
{
    auto digits = quantity(value).substr(2);
    return "0x" + std::string(bytes * 2 - digits.size(), '0') + digits;
}

class ContractsGraph : public testing::Test
{
protected:
    Context c;
    int64_t head = 5, fork = 0, failedAt = -1, span = 256;
    int calls = 0;
    bool changeOnLogs = false;
    const std::string a = valueHex(100, 20), b = valueHex(200, 20), d = valueHex(300, 20), e = valueHex(400, 20);
    const J getter = {{"type", "function"},
                      {"name", "source"},
                      {"stateMutability", "view"},
                      {"inputs", J::array()},
                      {"outputs", J::array({{{"type", "address"}}})}};
    const J event = {{"type", "event"},
                     {"name", "Set"},
                     {"anonymous", false},
                     {"inputs",
                      J::array({{{"type", "address"}, {"name", "editor"}, {"indexed", true}},
                                {{"type", "address"}, {"name", "target"}, {"indexed", false}}})}};
    const J abi = J::array({getter, event});
    const J poll = {{"role", "data"}, {"getter", "source()"}};
    const J listen = {{"role", "data"}, {"event", "Set(address,address)"}, {"field", "target"}};
    J logs = J::array();
    std::map<int64_t, int> readings;
    std::map<std::string, std::string> code;
    std::string implementation = valueHex(0), beacon = valueHex(0);

    J anchor(int64_t n) { return {{"number", n}, {"hash", valueHex(n + fork)}}; }

    void emit(int64_t n, int64_t seq, int target)
    {
        logs.push_back({{"address", a},
                        {"blockNumber", quantity(n)},
                        {"blockHash", valueHex(n + fork)},
                        {"logIndex", quantity(seq)},
                        {"transactionHash", valueHex(100 * n + seq)},
                        {"topics", J::array({abiSelector(event), valueHex(400)})},
                        {"data", valueHex(target)}});
    }

    J rpc(const std::string& method, const J& args)
    {
        if (method == "eth_getBlockByNumber")
        {
            int64_t n = args.at(0) == "latest" ? head : static_cast<int64_t>(number(args.at(0)));
            return {{"number", quantity(n)}, {"hash", valueHex(n + fork)}};
        }
        if (method == "eth_getLogs")
        {
            const auto& filter = args.at(0);
            EXPECT_EQ(filter.at("topics"), J::array({abiSelector(event)}));
            auto first = number(filter.at("fromBlock")), last = number(filter.at("toBlock"));
            if (last - first >= static_cast<uint64_t>(span)) throw Error(422, "Reduce range", "rpc_rejected", -32005);
            auto result = J::array();
            for (const auto& log : logs)
            {
                auto n = number(log.at("blockNumber"));
                if (n >= first && n <= last) result.push_back(log);
            }
            if (changeOnLogs) fork += 1000;
            return result;
        }
        EXPECT_EQ(args.back().at("requireCanonical"), true);
        if (method == "eth_getCode")
        {
            std::string key = args.at(0);
            return code.contains(key) ? code.at(key) : "0x00";
        }
        if (method == "eth_getStorageAt")
            return args.at(1) == "0x360894a13ba1a3210667c828492db98dca3e2076cc3735a920a3ca505d382bbc" ? implementation
                                                                                                      : beacon;
        if (method == "eth_call")
        {
            ++calls;
            int64_t n = number(args.back().at("blockHash")) - fork;
            if (n == failedAt) throw Error(422, "Read failed", "rpc_rejected");
            return valueHex(readings.contains(n) ? readings.at(n) : 200);
        }
        throw std::runtime_error("Unexpected RPC: " + method);
    }

    void SetUp() override
    {
        ASSERT_EQ(sqlite3_open(":memory:", &c.db), SQLITE_OK);
        c.profileEnabled = true;
        c.rpc = [this](const std::string& method, const J& args) { return rpc(method, args); };
        initTransactions(c);
        initGraph(c);
        initHistory(c);
    }

    void TearDown() override { EXPECT_EQ(sqlite3_close(c.db), SQLITE_OK); }

    J get(const std::string& path, J options = J::object())
    {
        options["chain_id"] = std::to_string(c.chainId);
        return graph(c, "GET", path, options);
    }

    J post(const std::string& path, J body)
    {
        body["chain_id"] = c.chainId;
        return graph(c, "POST", path, body);
    }

    J dependencies(const std::string& addr, J options = J::object())
    {
        return get("/dependencies/" + addr, std::move(options));
    }

    J follow(const J& rules)
    {
        return post("/follow", {{"address", a}, {"from_block", 1}, {"abi", abi}, {"dependencies", rules}});
    }
};

TEST_F(ContractsGraph, RejectsAmbiguousInvalidAndConflictingRulesAtomically)
{
    J overloaded = getter;
    overloaded["inputs"] = J::array({{{"type", "uint256"}}});
    EXPECT_THROW(
        validateDependencies(J::array({getter, overloaded}), J::array({{{"getter", "source"}, {"role", "data"}}})),
        Error);
    EXPECT_THROW(validateDependencies(abi, J::array({poll, poll})), Error);
    EXPECT_THROW(validateDependencies(abi, J::array({{{"event", "Set"}, {"role", "bad"}}})), Error);
    EXPECT_THROW(validateDependencies(abi, J::array({{{"getter", "source"}, {"role", "bad role"}}})), Error);
    EXPECT_THROW(follow(J::array({{{"role", "initial"}, {"address", b}}})), Error);
    EXPECT_EQ(follow(J::array({poll})).at("tracked"), 1);
    auto extra = poll;
    extra["role"] = "extra";
    EXPECT_THROW(follow(J::array({extra, listen})), Error);
    EXPECT_EQ(get("/watch").at("tracked"), 1);
    EXPECT_EQ(registerDeployment(c, a, abi, J::array({extra, listen}), anchor(1)), J::array({"data"}));
    EXPECT_EQ(get("/watch").at("tracked"), 2);
}

TEST_F(ContractsGraph, BidirectionalTraversalIsBoundedCycleSafeAndChainScoped)
{
    for (const auto& [owner, target] : std::map<std::string, std::string> {{a, b}, {b, d}, {d, a}})
        registerDeployment(c, owner, J::array(), J::array({{{"role", "next"}, {"address", target}}}), anchor(1));
    syncGraph(c, head);
    const auto first = dependencies(a, {{"depth", "8"}, {"limit", "2"}, {"strict", "true"}});
    ASSERT_EQ(first.at("edges").size(), 2u);
    EXPECT_EQ(first.at("edges").at(1).at("to"), d);
    auto last = dependencies(a, {{"depth", "8"}, {"cursor", first.at("next_cursor")}});
    EXPECT_EQ(last.at("edges").size(), 1u);
    EXPECT_EQ(last.at("edges").at(0).at("to"), a);
    EXPECT_EQ(last.at("next_cursor"), nullptr);
    EXPECT_EQ(dependencies(d, {{"direction", "in"}, {"depth", "2"}}).at("edges").at(1).at("from"), a);
    EXPECT_THROW(dependencies(d, {{"direction", "in"}, {"depth", "2"}, {"history", "true"}}), Error);
    EXPECT_THROW(dependencies(d, {{"depth", "0"}}), Error);
    EXPECT_THROW(dependencies(d, {{"cursor", first.at("next_cursor")}}), Error);
    EXPECT_THROW(dependencies(a, {{"at_block", "6"}}), Error);
    c.chainId = 12345;
    EXPECT_TRUE(dependencies(a).at("edges").empty());
}

TEST_F(ContractsGraph, BatchesEveryGetterBlockAndPreservesEventEvidenceAcrossRetries)
{
    head = 36;
    readings = {{8, 300}, {9, 200}, {33, 400}};
    emit(8, 3, 300);
    emit(8, 2, 400);
    emit(8, 2, 400);
    auto both = listen;
    both["getter"] = "source";
    auto status = follow(J::array({both}));
    EXPECT_EQ(status.at("roles").at(0).at("indexed_through"), 32);
    EXPECT_THROW(dependencies(a, {{"strict", "true"}}), Error);
    EXPECT_THROW(dependencies(e, {{"direction", "in"}, {"strict", "true"}}), Error);
    EXPECT_EQ(dependencies(a, {{"strict", "true"}, {"at_block", "8"}}).at("edges").at(0).at("sequence"), 3);
    const auto edges = dependencies(a, {{"history", "true"}}).at("edges");
    ASSERT_EQ(edges.size(), 4u);
    EXPECT_EQ(edges.at(1).at("to"), e);
    EXPECT_EQ(edges.at(1).at("end_block"), 8);
    EXPECT_EQ(edges.at(2).at("source"), "event");
    EXPECT_EQ(edges.at(3).at("source"), "getter");
    failedAt = 35;
    EXPECT_EQ(syncGraph(c, head).at("failed"), 1);
    EXPECT_EQ(dependencies(a, {{"history", "true"}}).at("edges"), edges);
    initGraph(c);
    failedAt = -1;
    EXPECT_EQ(syncGraph(c, head).at("failed"), 0);
    EXPECT_EQ(dependencies(a, {{"history", "true"}, {"strict", "true"}}).at("edges").size(), 6u);
    EXPECT_EQ(calls, 39);
}

TEST_F(ContractsGraph, LocalBudgetDoesNotMarkRuleAsBroken)
{
    follow(J::array({listen}));
    ++head;
    c.rpc = [&](const std::string& method, const J& args)
    {
        if (method == "eth_getLogs") fail(429, "Limit", "rpc_budget_exceeded");
        return rpc(method, args);
    };
    try
    {
        syncGraph(c, head, a);
        FAIL() << "Expected budget denial";
    }
    catch (const Error& e)
    {
        EXPECT_EQ(e.code, "rpc_budget_exceeded");
    }
    EXPECT_EQ(graphStatus(c).at("failed"), 0);
    c.rpc = [&](const std::string& method, const J& args) { return rpc(method, args); };
    EXPECT_EQ(syncGraph(c, head, a).at("failed"), 0);
}

TEST_F(ContractsGraph, RangeReductionAndConflictingLogsDoNotSkipBlocks)
{
    span = 2;
    emit(1, 0, 200);
    emit(3, 0, 300);
    emit(3, 0, 400);
    EXPECT_EQ(follow(J::array({listen})).at("roles").at(0).at("indexed_through"), 2);
    EXPECT_EQ(syncGraph(c, head).at("failed"), 1);
    logs.erase(2);
    EXPECT_EQ(syncGraph(c, head).at("failed"), 0);
    EXPECT_EQ(dependencies(a).at("edges").at(0).at("to"), d);
    changeOnLogs = true;
    EXPECT_EQ(syncGraph(c, head).at("failed"), 1);
    EXPECT_EQ(graphStatus(c, a).at("roles").at(0).at("indexed_through"), 4);
    EXPECT_THROW(dependencies(a, {{"strict", "true"}}), Error);
    changeOnLogs = false;
    EXPECT_EQ(syncGraph(c, head).at("failed"), 1);
    EXPECT_TRUE(dependencies(a).at("edges").empty());
}

TEST_F(ContractsGraph, CursorBindsPrefixAndVersionedChangesRetainAudit)
{
    readings = {{2, 300}, {4, 400}, {5, 400}};
    follow(J::array({poll}));
    auto first = dependencies(a, {{"history", "true"}, {"limit", "1"}, {"at_block", "3"}});
    ASSERT_TRUE(first.at("truncated") == true);
    J next = {{"history", "true"}, {"cursor", first.at("next_cursor")}, {"strict", "true"}};
    J change = {{"action", "disable"},
                {"address", a},
                {"role", "data"},
                {"expected_hash", valueHex(1)},
                {"expected_version", 1}};
    auto disabled = post("/watch", change);
    EXPECT_EQ(disabled.at("roles").at(0).at("disabled"), true);
    EXPECT_THROW(post("/watch", change), Error);
    EXPECT_TRUE(dependencies(a, {{"strict", "true"}}).at("edges").empty());
    EXPECT_EQ(dependencies(a, next).at("edges").size(), 2u);
    EXPECT_EQ(dependencies(a, {{"history", "true"}}).at("edges").back().at("end_block"), 5);
    change["action"] = "reanchor";
    change["expected_version"] = 2;
    change["from_block"] = 1;
    EXPECT_EQ(post("/watch", change).at("roles").at(0).at("version"), 3);
    EXPECT_THROW(dependencies(a, next), Error);
    change["action"] = "replace";
    change["expected_version"] = 3;
    change["from_block"] = 4;
    change["abi"] = J::array();
    change["dependency"] = {{"role", "data"}, {"address", e}};
    post("/watch", change);
    EXPECT_EQ(dependencies(a).at("edges").at(0).at("version"), 4);
    EXPECT_EQ(row(c.db, "SELECT count(*) n FROM evm_rule_audit").at("n"), 3);
    EXPECT_EQ(row(c.db, "SELECT count(*) n FROM evm_archived_edges WHERE version=1").at("n"), 4);
}

TEST_F(ContractsGraph, OperatorDisableSurvivesReinclusionAndPublicFollow)
{
    auto start = anchor(1);
    start["tx_hash"] = valueHex(88);
    registerDeployment(c, a, abi, J::array({poll}), start);
    syncGraph(c, head);
    post("/watch",
         {{"action", "disable"},
          {"address", a},
          {"role", "data"},
          {"expected_hash", valueHex(1)},
          {"expected_version", 1}});
    removeDeployment(c, a, valueHex(88));
    fork = 1000;
    initGraph(c);
    follow(J::array({poll}));
    start["hash"] = valueHex(1001);
    registerDeployment(c, a, abi, J::array({poll}), start);
    syncGraph(c, head);
    auto status = get("/watch", {{"address", a}});
    EXPECT_EQ(status.at("tracked"), 0);
    EXPECT_EQ(status.at("roles").at(0).at("version"), 4);
    EXPECT_TRUE(dependencies(a, {{"strict", "true"}}).at("edges").empty());
}

TEST_F(ContractsGraph, ReferenceMismatchAndLagCannotRewriteAnEstablishedAnchor)
{
    follow(J::array({poll}));
    head = 3;
    EXPECT_EQ(syncGraph(c, 2).at("tip"), 5);
    EXPECT_FALSE(dependencies(a).at("complete").get<bool>());
    head = 6;
    c.reference = [&](const std::string& method, const J& args)
    {
        auto header = rpc(method, args);
        header["hash"] = valueHex(900);
        return header;
    };
    EXPECT_THROW(syncGraph(c, head), Error);
    EXPECT_EQ(graphStatus(c).at("tip"), 5);
}

TEST_F(ContractsGraph, DeepIncomingPaginationReplaysLargeFanoutWithoutDuplicates)
{
    atomic(c.db,
           [&]
           {
               for (int n = 1000; n < 1505; ++n)
                   registerDeployment(
                       c, valueHex(n, 20), J::array(), J::array({{{"role", "next"}, {"address", a}}}), anchor(1));
           });
    syncGraph(c, head);
    J options = {{"direction", "in"}, {"depth", "2"}, {"strict", "true"}};
    const auto first = dependencies(a, options);
    ASSERT_EQ(first.at("edges").size(), 500u);
    EXPECT_EQ(first.at("truncated"), true);
    options["cursor"] = first.at("next_cursor");
    const auto last = dependencies(a, options);
    ASSERT_EQ(last.at("edges").size(), 5u);
    EXPECT_EQ(last.at("edges").at(0).at("from"), valueHex(1500, 20));
    EXPECT_EQ(last.at("next_cursor"), nullptr);
    options["cursor"] = "malformed";
    EXPECT_THROW(dependencies(a, options), Error);
}

TEST_F(ContractsGraph, StaticDeclarationsRequireVerificationWhenRestored)
{
    sql(c.db, "DELETE FROM evm_graph_migrations WHERE name='versioned-rules'");
    sql(c.db, "INSERT INTO evm_graph_tip VALUES(?,1,NULL)", {c.chainId});
    sql(c.db,
        R"(INSERT INTO evm_dependency_edges(chain_id,owner,role,target,evidence,start_block,block_hash,sequence)
                VALUES(?,?,'source',?,'declared',1,?,-1))",
        {c.chainId, a, b, valueHex(1)});
    initGraph(c);
    EXPECT_EQ(graphStatus(c).at("tracked"), 1);
    EXPECT_THROW(dependencies(a, {{"strict", "true"}}), Error);
    syncGraph(c, head);
    EXPECT_EQ(dependencies(a, {{"strict", "true"}}).at("edges").at(0).at("to"), b);
    registerDeployment(c, a, J::array(), J::array({{{"role", "source"}, {"address", b}}}), anchor(1));
    EXPECT_EQ(dependencies(a, {{"history", "true"}}).at("edges").size(), 1u);
}

TEST_F(ContractsGraph, DiscoveryPinsClonesBeaconsAndCatalogueVersions)
{
    const std::string clone = "0x363d3d373d3d3d363d73" + d.substr(2) + "5af43d82803e903d91602b57fd5bf3";
    code[a] = clone;
    auto cloneInfo = post("/discover", {{"address", a}});
    ASSERT_EQ(cloneInfo.at("findings").size(), 1u);
    EXPECT_EQ(cloneInfo.at("findings").front().at("address"), d);
    EXPECT_EQ(cloneInfo.at("dynamic_sites").front().at("pc"), 31);
    EXPECT_EQ(versionAt(c, a, clone, anchor(head)).at("implementation"), d);
    code[d] = "0xf4";
    EXPECT_THROW(versionAt(c, a, clone, anchor(head)), Error);
    code[a] = "0xf4";
    beacon = valueHex(400);
    auto info = post("/discover", {{"address", a}, {"abi", J::array()}});
    EXPECT_EQ(info.at("findings").at(0).at("source"), "beacon");
    EXPECT_EQ(info.at("findings").at(1).at("source"), "beacon_implementation");
    auto version = versionAt(c, a, "0xf4", anchor(head));
    EXPECT_EQ(version.at("beacon"), e);
    EXPECT_EQ(version.at("implementation"), b);
    implementation = valueHex(100);
    EXPECT_THROW(versionAt(c, a, "0xf4", anchor(head)), Error);
    EXPECT_EQ(post("/discover", {{"address", a}, {"abi", J::array()}}).at("unresolved").back(),
              "Both ERC-1967 slots are nonzero. Beacon implementation not queried");
    EXPECT_EQ(graphStatus(c).at("tracked"), 0);
    code[a] = "0x";
    EXPECT_THROW(post("/discover", {{"address", a}}), Error);
    EXPECT_THROW(post("/discover", {{"address", a}, {"block", "pending"}}), Error);
}

TEST_F(ContractsGraph, DiscoverySkipsPushDataAndMetadataAndBoundsAllFindings)
{
    auto literal = "73" + b.substr(2);
    code[a] = "0x7f" + std::string(64, 'f') + literal + literal + "f1fa" + "fea2646970667358221220" +
              std::string(64, 'f') + "64736f6c634300081e0033";
    auto info = post("/discover", {{"address", a}, {"abi", abi}});
    ASSERT_EQ(info.at("findings").size(), 2u);
    EXPECT_EQ(info.at("findings").at(1).at("evidence"), "source()");
    EXPECT_EQ(info.at("dynamic_sites").size(), 2u);
    EXPECT_EQ(info.at("dynamic_sites").at(0).at("pc"), 75);
    EXPECT_EQ(info.at("truncated"), false);
    auto many = J::array();
    calls = 0;
    for (int i = 0; i < 17; ++i)
    {
        auto method = getter;
        method["name"] = "a" + std::to_string(i);
        many.push_back(method);
    }
    code[a] = "0x" + std::string(514, 'f');
    for (int i = 1; i <= 129; ++i)
        code[a] += "73" + valueHex(i, 20).substr(2);
    auto result = post("/discover", {{"address", a}, {"abi", many}});
    EXPECT_EQ(result.at("truncated"), true);
    EXPECT_EQ(result.at("findings").size(), 144u);
    EXPECT_EQ(result.at("dynamic_sites").size(), 256u);
    EXPECT_EQ(calls, 16);
}

TEST_F(ContractsGraph, CatalogueFiltersMatchOneOverloadAndRequireVerifiedUsage)
{
    const auto fragments = J::parse(R"([
        {"type":"function","name":"play","inputs":[{"type":"tuple[]","components":[{"type":"address"},{"type":"uint256"}]}]},
        {"type":"function","name":"play","inputs":[{"type":"uint256"}]},
        {"type":"function","name":"mute","inputs":[{"type":"address"}]},
        {"type":"function","name":"reset","inputs":[]}
    ])");
    sql(c.db, "INSERT INTO evm_intents VALUES('id',?,10,'{}',?)", {c.chainId, valueHex(88)});
    sql(c.db, "INSERT INTO evm_provenance VALUES(?,?)", {valueHex(88), J {{"artifact_status", "compiled"}}});
    sql(c.db,
        "INSERT INTO evm_contracts VALUES(?,?,?,?,?,?,?,?,?,?)",
        {c.chainId, a, "Stage", d, valueHex(88), 1, valueHex(1), hashHex("0x00"), fragments, J::array()});
    const auto page =
        get("/deployments",
            {{"q", "staGe"}, {"q_method", "play"}, {"q_abi", "(address,uint256)[]"}, {"q_status", "compiled"}});
    EXPECT_EQ(page.at("total"), 1);
    EXPECT_EQ(page.at("items").at(0).at("name"), "Stage");
    EXPECT_EQ(get("/deployments", {{"q_method", "play(uint256)"}}).at("total"), 1);
    EXPECT_EQ(get("/deployments", {{"q_method", "play"}, {"q_abi", "address"}}).at("total"), 0);
    EXPECT_EQ(get("/deployments", {{"q_abi", ""}}).at("total"), 1);
    EXPECT_TRUE(get("/deployments", {{"offset", "1"}}).at("items").empty());
    EXPECT_EQ(get("/deployments/" + a).at("abi"), fragments);
    EXPECT_THROW(get("/deployments", {{"q_method", "play(uint)"}}), Error);
    EXPECT_THROW(get("/deployments", {{"q_abi", "x"}}), Error);
    EXPECT_THROW(get("/deployments", {{"q_method", "play(uint256)"}, {"q_abi", "address"}}), Error);
    EXPECT_THROW(get("/deployments", {{"q_used", "true"}}), Error);
    for (int n = 0; n <= head; ++n)
        sql(c.db,
            "INSERT INTO evm_history_blocks VALUES(?,?,?,?,?,0)",
            {c.chainId, n, valueHex(n), valueHex(n ? n - 1 : 0), n == 2});
    EXPECT_EQ(get("/deployments", {{"q_used", "false"}}).at("total"), 1);
    sql(c.db, "INSERT INTO evm_executions VALUES(?,2,0,?,1,'0x','0','0x','50000')", {c.chainId, valueHex(99)});
    sql(c.db,
        "INSERT INTO evm_observations VALUES(?,2,0,0,0,'call',?,?,?)",
        {c.chainId, d, a, J {{"op", "CALL"}, {"success", true}, {"reverted", false}}});
    EXPECT_EQ(get("/deployments", {{"q_used", "true"}}).at("total"), 1);
    sql(c.db, "UPDATE evm_observations SET body=json_set(body,'$.reverted',1)");
    EXPECT_EQ(get("/deployments", {{"q_used", "true"}}).at("total"), 0);
    c.profileEnabled = false;
    EXPECT_THROW(get("/deployments", {{"q_used", "false"}}), Error);
}
} // namespace
} // namespace dcn::contracts
