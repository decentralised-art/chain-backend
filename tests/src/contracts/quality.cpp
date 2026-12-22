#include "compiler.hpp"
#include "demand.hpp"
#include "quality.hpp"
#include "tx.hpp"

#include <cstdlib>
#include <gtest/gtest.h>

namespace dcn::contracts
{
namespace
{
class GraphQuality : public ::testing::Test
{
protected:
    Context c;
    const std::string root = "0x" + std::string(40, '1'), impl = "0x" + std::string(40, '2');
    const std::string beacon = "0x" + std::string(40, '3'), hash = "0x" + std::string(64, 'a');
    const std::string empty = "0x" + std::string(64, '0');
    std::string code = "0x73" + beacon.substr(2) + "f4", version = "0xf3";
    std::string direct = word(impl), indirect = empty;
    int calls = 0;
    static std::string word(const std::string& addr) { return "0x" + std::string(24, '0') + addr.substr(2); }

    void SetUp() override
    {
        ASSERT_EQ(sqlite3_open(":memory:", &c.db), SQLITE_OK);
        sql(c.db, "PRAGMA foreign_keys=ON");
        c.chainId = 1;
        initDemand(c);
        c.rpc = [&](const std::string& method, const J& params) -> J
        {
            ++calls;
            if (method == "eth_getCode") return params[0] == root ? code : version;
            if (method == "eth_getStorageAt")
                return params[1].get<std::string>().starts_with("0x3608") ? direct : indirect;
            EXPECT_EQ(method, "eth_call");
            EXPECT_EQ(params[0].at("to"), beacon);
            EXPECT_EQ(params[0].at("data"), "0x5c60da1b");
            return word(impl);
        };
    }
    void TearDown() override { EXPECT_EQ(sqlite3_close(c.db), SQLITE_OK); }
    J view(std::string addr = "", std::string direction = "out")
    {
        return demandRelations(c, addr.empty() ? root : addr,
                               {{"scope", "demand"}, {"chain_id", "1"}, {"direction", direction}, {"quality", "true"},
                                {"from_block", "1"}, {"to_block", "5"}}, true).at("quality");
    }
    void capture(int n) { saveProxy(c, sampleProxy(c, root, n, hash)); }
};

TEST_F(GraphQuality, ComparesPointObservationsInHeightOrderAndRetainsReverseLinks)
{
    capture(1);
    version = "0xf2";
    capture(3);
    capture(4);
    direct = empty;
    indirect = word(beacon);
    capture(5);
    const auto before = calls;
    const auto summary = view();
    const auto& points = summary.at("proxy_history");
    ASSERT_EQ(points.size(), 4u);
    EXPECT_EQ(points[0]["kind"], "eip1967");
    EXPECT_EQ(points[0]["changed"], nullptr);
    EXPECT_EQ(points[1]["changed"], true);
    EXPECT_EQ(points[2]["changed"], false);
    EXPECT_EQ(points[3]["kind"], "beacon");
    EXPECT_EQ(points[3]["beacon"], beacon);
    EXPECT_EQ(points[3]["implementation"], impl);
    EXPECT_EQ(summary.at("covered_blocks"), 0);
    EXPECT_EQ(summary.at("last_checked_at"), nullptr);
    EXPECT_EQ(view(impl, "in").at("static_edges").size(), 4u);
    EXPECT_EQ(view(beacon, "in").at("static_edges").size(), 5u);
    EXPECT_EQ(calls, before);
    EXPECT_THROW(capture(1), Error);
}

TEST_F(GraphQuality, RecognizesCloneAndDoesNotInventTargetsForConflictingSlotsOrAbsentCode)
{
    code = "0x363d3d373d3d3d363d73" + impl.substr(2) + "5af43d82803e903d91602b57fd5bf3";
    capture(1);
    EXPECT_EQ(calls, 2);
    code = "0xf4";
    indirect = word(beacon);
    capture(2);
    code = "0x";
    capture(3);
    code = "0xf4";
    indirect = "0xab";
    EXPECT_THROW(capture(4), Error);
    const auto points = view().at("proxy_history");
    ASSERT_EQ(points.size(), 3u);
    EXPECT_EQ(points[0]["kind"], "eip1167");
    EXPECT_EQ(points[1]["kind"], "unresolved");
    EXPECT_EQ(points[1]["implementation"], nullptr);
    EXPECT_EQ(points[2]["kind"], "none");
    EXPECT_EQ(points[2]["code_hash"], nullptr);
    EXPECT_EQ(view(impl, "in").at("static_edges").size(), 1u);
}

TEST_F(GraphQuality, CoverageUnionsOverlapsAndDistinguishesNegativeReportsFromMissingBlocks)
{
    initGraph(c);
    sql(c.db, "INSERT INTO evm_dependency_edges(chain_id,owner,role,target,evidence,start_block,block_hash,sequence) "
              "VALUES(1,?,'peer',?,'declared',1,?,0)", {root, impl, hash});
    sql(c.db, "INSERT INTO evm_demand_scopes VALUES(1,1,1,2,?, 'trace_filter',?,'out',23,0),"
              "(2,1,2,3,?, 'trace_filter',?,'out',26,0),(3,1,5,5,?, 'trace_block','','',25,0)",
        {hash, root, hash, root, hash});
    sql(c.db, "INSERT INTO evm_demand_dual VALUES(2)");
    const auto q = view();
    EXPECT_EQ(q.at("covered_blocks"), 4);
    EXPECT_EQ(q.at("dual_blocks"), 2);
    EXPECT_EQ(q.at("first_checked_at"), 23);
    EXPECT_EQ(q.at("last_checked_at"), 26);
    EXPECT_EQ(q.at("missing_ranges"), J::array({{{"from_block", 4}, {"to_block", 4}}}));
    EXPECT_EQ(q.at("static_edges")[0]["source"], "catalogue:declared");
    EXPECT_EQ(view(impl, "in").at("covered_blocks"), 1);
    EXPECT_EQ(view(impl, "in").at("static_edges")[0]["from"], root);
}

TEST_F(GraphQuality, OnlyUsedCompilerMetadataCanLinkLicenseToACompiledDeployment)
{
    if (!std::getenv("DCN_SOLC_30")) GTEST_SKIP() << "Requires pinned solc 0.8.30";
    initTransactions(c);
    const J sources = {{"C.sol", "// SPDX-License-Identifier: MIT\npragma solidity ^0.8.30; contract C {}"},
                       {"D.sol", "// SPDX-License-Identifier: Unlicense\npragma solidity ^0.8.30; contract D {}"}};
    const auto artifact = compileContract({{"sources", sources}, {"contract", "C"}, {"entry", "C.sol"}}, "local");
    EXPECT_EQ(artifact.at("source_hashes").size(), 2u);
    EXPECT_EQ(artifact.at("source_licenses").size(), 1u);
    rememberCompilation(c, artifact);
    sql(c.db, "INSERT INTO evm_intents VALUES('job',1,0,'{}',?)", {hash});
    sql(c.db, "INSERT INTO evm_contracts VALUES(1,?,'C',?,?,1,?,?,'[]','[]')", {root, impl, hash, hash, hash});
    EXPECT_EQ(view().at("sources")[0]["origin"], "unknown");
    sql(c.db, "INSERT INTO evm_provenance VALUES(?,?)",
        {hash, J{{"artifact_status", "compiled"}, {"artifact_hash", artifact.at("artifact_hash")}}});
    const auto units = view().at("sources");
    ASSERT_EQ(units.size(), 1u);
    EXPECT_EQ(units[0]["source_hash"], artifact.at("source_hashes").at("C.sol"));
    EXPECT_EQ(units[0]["license"], "MIT");
    EXPECT_EQ(units[0]["origin"], "solc_metadata");
}
} // namespace
} // namespace dcn::contracts
