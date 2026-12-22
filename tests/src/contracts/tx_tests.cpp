#include "crypto.hpp"
#include "tx_internal.hpp"
#include "tx_recovery.hpp"

#include <filesystem>
#include <gtest/gtest.h>

namespace dcn::contracts
{
namespace
{
using std::string;

// Generated with ethers v6 for an isolated chain, nonce 0, gas 60000,
// tip 2, max fee 22 and 0x60006000f3 as the creation data.
const string sender = "0x9d8a62f656a8d1615c1294fd71e9cfb3e4855a4f";
const string deployed = "0x72665d3e94cb4f374b7728f1ab21a3115c4d50eb";
const string raw = "0x02f855827a6980021682ea6080808560006000f3c080a05cf633bceded1ea9b96b08619d40d47d93148525a33"
                   "dd0c22471ac210c74db88a07d8f72cc1bf3bc43d152f955e1afdaae2d35d63b7fbe6c3970e0de9d6cf1678e";
const string hash = "0x779e269f024b69051c47252f4a8ffc105952bb192edec39ef83963ffd664cda4";
const string signedValue = "0x02f866827a6980021682ea60809104000000000000000000000000000000008560006000f3c001a07fd692d9e"
                           "73aeda910ed59862271e18f99317663109d9592ec614991e7d090cda033861781b8034339d22e83e9e912fb9"
                           "b07257f8b409164bd7ff29e585601690b";
const string head = "0x" + string(64, 'a');
const string forkHash = "0x" + string(64, 'b');
const string maxAmount = "0x" + string(64, 'f');
const J abi = J::parse(R"([{"type":"function","name":"read","inputs":[],"outputs":[{"type":"uint256"}]}])");

class ContractsTransactions : public testing::Test
{
protected:
    Context c;
    int sends = 0;
    uint64_t latest = 1, pending = 0;
    bool timeout = false, reject = false, codeFailure = false;
    string branch = head, runtime = "0x602a", balance = maxAmount;
    J transaction, receipt, replacement;
    J spec = {{"chain_id", 31337},
              {"kind", "deploy"},
              {"from", sender},
              {"abi", abi},
              {"name", "Voice"},
              {"bytecode", "0x60006000f3"},
              {"idempotency_key", "unit-test.1"}};

    void SetUp() override
    {
        ASSERT_EQ(sqlite3_open(":memory:", &c.db), SQLITE_OK);
        c.rpc = [this](const string& method, const J& params) -> J
        {
            EXPECT_TRUE(params.is_array()) << method;
            if (method == "eth_chainId") return "0x7a69";
            if (method == "eth_getBalance") return balance;
            if (method == "eth_estimateGas") return "0xc350";
            if (method == "eth_getTransactionCount")
            {
                if (params.at(1) == "pending") return quantity(pending);
                if (params.at(1) == "latest") return quantity(pending);
                return replacement.is_null() || params.at(1) == "0x0" ? "0x0" : "0x1";
            }
            if (method == "eth_getBlockByNumber")
            {
                auto tag = params.at(0) == "latest" ? J(quantity(latest)) : params.at(0);
                return {{"number", tag},
                        {"hash", branch},
                        {"baseFeePerGas", "0xa"},
                        {"gasLimit", "0x100000"},
                        {"transactions", J::array({replacement})}};
            }
            if (method == "eth_maxPriorityFeePerGas") return "0x2";
            if (method == "eth_sendRawTransaction")
            {
                ++sends;
                EXPECT_EQ(params.at(0).get<string>(), raw);
                if (timeout) fail(502, "Timeout", "node_unavailable");
                if (reject) fail(422, "insufficient funds", "rpc_rejected");
                return hash;
            }
            if (method == "eth_getTransactionByHash") return transaction;
            if (method == "eth_getTransactionReceipt") return receipt;
            if (method == "eth_getCode")
            {
                if (codeFailure) fail(502, "Code unavailable", "node_unavailable");
                return runtime;
            }
            if (method == "eth_call")
            {
                EXPECT_TRUE(params.at(1).at("requireCanonical").get<bool>());
                return "0x" + string(62, '0') + "2a";
            }
            throw std::runtime_error("Unexpected RPC " + method);
        };
        c.relay = true;
        c.project = "unit_test";
        initTransactions(c);
        initGraph(c);
    }

    void TearDown() override { EXPECT_EQ(sqlite3_close(c.db), SQLITE_OK); }

    J approval(const J& nonces)
    {
        auto ack = row(c.db, "SELECT uuid,hold FROM evm_lineage");
        ack.update({{"project", c.project}, {"chain_id", c.chainId}, {"pt_reconciled", true},
                    {"mcp_reconciled", true}, {"nonces", nonces}});
        return ack;
    }

    void expectBlocked(const string& code)
    {
        EXPECT_FALSE(c.relay);
        for (const string path : {"/prepare", "/send"})
        {
            try
            {
                transactions(c, path, J::object());
                FAIL() << path;
            }
            catch (const Error& e)
            {
                EXPECT_EQ(e.code, code);
                EXPECT_EQ(e.status, 503);
            }
        }
    }

    J state(const J& proposal) { return transactions(c, "/status", {{"chain_id", 31337}, {"id", proposal.at("id")}}); }

    void include()
    {
        pending = 1;
        transaction = {{"hash", hash},
                       {"type", "0x2"},
                       {"from", sender},
                       {"chainId", "0x7a69"},
                       {"nonce", "0x0"},
                       {"to", nullptr},
                       {"input", "0x60006000f3"},
                       {"value", "0x0"},
                       {"accessList", J::array()},
                       {"gas", "0xea60"},
                       {"maxFeePerGas", "0x16"},
                       {"maxPriorityFeePerGas", "0x2"},
                       {"blockHash", head}};
        receipt = {{"transactionHash", hash},
                   {"blockNumber", "0x1"},
                   {"blockHash", head},
                   {"gasUsed", "0xc350"},
                   {"status", "0x1"},
                   {"contractAddress", deployed},
                   {"logs", J::array()}};
    }
};

TEST(ContractsAbi, JournalFingerprintMatchesCanonicalJson)
{
    const J request = J::parse(R"({"chain_id":31337,"kind":"deploy","args":[{"ok":false,"text":"Łódź","n":1.0}],
        "name":"🎹","idempotency_key":"unit-test.1","from":"0x9d8a62f656a8d1615c1294fd71e9cfb3e4855a4f"})");
    EXPECT_EQ(tx::digest(request), "948f6a05361e74c131f9ddc5f618ebb7a43b4b6768830aa8e5490188cc6cf64c");
    EXPECT_EQ(tx::digest(abi), "52c36d87d54d8e0c0e36362e366b84305b455f22878cc5a5fe5fc5cf23cc6fd5");
    const auto extra = J::parse(R"({"args":[4,3.0,"10"],"abi":[{"2":true,"10":false,"🎹":0,"Ｚ":1}]})");
    EXPECT_EQ(tx::digest(extra), "300974ff7a4f4e9b38b3cfa71b91d814352dc8a439c5ab8d379491eee9d02fbc");
}

TEST_F(ContractsTransactions, StrictTypedInputsAndRequiredFields)
{
    auto input = J::parse(R"([{"type":"function","name":"read","inputs":[{"type":"uint"}]}])");
    EXPECT_EQ(abiEncode(input, "read(uint256)", {2.0}), abiEncode(input, "read", {2}));
    EXPECT_THROW(abiEncode(input, "read(uint)", {2}), Error);
    EXPECT_THROW(abiEncode(input, "read", {2.5}), Error);
    EXPECT_THROW(abiEncode(input, "read", {9007199254740992ULL}), Error);
    EXPECT_NO_THROW(abiEncode(input, "read", {2}, true));
    input[0]["constant"] = true;
    EXPECT_THROW(abiEncode(input, "read", {2}, true), Error);
    input[0]["inputs"][0]["name"] = "not valid";
    EXPECT_THROW(validateAbi(input), Error);
    input[0]["inputs"][0]["name"] = "pitch";
    input[0]["inputs"][0]["indexed"] = true;
    EXPECT_THROW(validateAbi(input), Error);
    for (const string field : {"chain_id", "from", "abi", "kind", "bytecode", "name"})
    {
        J request = spec;
        request.erase(field);
        EXPECT_THROW(transactions(c, "/prepare", request), Error);
    }
    for (J value : J::array({nullptr, 1, true, "0x1", "01", "-1", string(78, '9')}))
    {
        J request = spec;
        request["value"] = value;
        EXPECT_THROW(transactions(c, "/prepare", request), Error);
    }
    J write = {
        {"chain_id", 31337}, {"kind", "write"}, {"from", sender}, {"to", deployed}, {"data", "0x"}, {"value", "17"}};
    EXPECT_EQ(transactions(c, "/prepare", write).at("transaction").at("value"), "17");
    write["method"] = "read";
    EXPECT_THROW(transactions(c, "/prepare", write), Error);
    J request = spec;
    request["name"] = "Voice\u00a0";
    EXPECT_THROW(transactions(c, "/prepare", request), Error);
    EXPECT_EQ(row(c.db, "SELECT count(*) n FROM evm_intents").at("n"), 1);
}

TEST(ContractsAbi, TypedNestedValuesAndCanonicalSignatures)
{
    J f = J::parse(R"({"type":"function","name":"pulse","inputs":[{"type":"tuple[]","components":[
        {"name":"text","type":"string"},{"name":"ok","type":"bool"},{"name":"n","type":"int24"}]},
        {"type":"uint[2]"}]})");
    const auto big = uintDecimal("0x8" + string(63, '0'));
    J args = J::array({J::array({J {{"text", "Łódź"}, {"ok", false}, {"n", -3}}}), J::array({"19", big})});
    EXPECT_EQ(abiSignature(f), "pulse((string,bool,int24)[],uint256[2])");
    const auto data = abiEncode(J::array({f}), "pulse", args).at("data").get<string>();
    EXPECT_EQ(hashHex(data), "0x128653883a154f888f6ce3b4cae8e94b05621ea9614ae972b510423402705a52");
    args[0][0] = J::array({"Łódź", false, "-3"});
    EXPECT_EQ(abiDecode(f.at("inputs"), "0x" + data.substr(10)), args);
    args[0][0][1] = "false";
    EXPECT_THROW(abiEncode(J::array({f}), "pulse", args), Error);
    EXPECT_THROW(abiDecode(f.at("inputs"), "0x" + string(64, 'f') + data.substr(74)), Error);
    EXPECT_THROW(abiDecode(J::parse(R"([{"type":"int8"}])"), "0x" + string(62, '0') + "80"), Error);
    EXPECT_THROW(uintQuantity("01"), Error);
    EXPECT_THROW(uintAddMul(uintDecimal(maxAmount), "1"), Error);
}

TEST(ContractsAbi, IndexedEventAndOverloads)
{
    auto event = J::parse(R"({"type":"event","name":"Changed","inputs":[
        {"name":"next","type":"address","indexed":true},{"type":"uint64"}]})");
    J result =
        abiEvent(event, {abiSelector(event), "0x" + string(24, '0') + sender.substr(2)}, "0x" + string(63, '0') + "1");
    EXPECT_EQ(result.at(0), "0x9d8A62f656a8d1615C1294fd71e9CFb3E4855A4F");
    EXPECT_EQ(result.at(1), "1");
    auto overloads = abi;
    overloads[0]["stateMutability"] = "view";
    overloads.push_back(J::parse(R"({"type":"function","name":"read","inputs":[{"type":"bool"}]})"));
    EXPECT_THROW(abiEncode(overloads, "read", {true}), Error);
    EXPECT_THROW(abiEncode(overloads, "read()", J::array(), true), Error);
    EXPECT_EQ(abiEncode(overloads, "read(bool)", {true}).at("data").get<string>().size(), 74u);
}

TEST_F(ContractsTransactions, IdempotencyLeasesAndPreflight)
{
    auto first = transactions(c, "/prepare", spec);
    EXPECT_EQ(first.at("max_cost"), "1320000");
    EXPECT_EQ(transactions(c, "/prepare", spec), first);
    J request = {{"chain_id", 31337}, {"idempotency_key", "unit-test.1"}, {"preflight", true}};
    EXPECT_EQ(transactions(c, "/status", request).at("preflight"), true);
    balance = "0x0";
    EXPECT_THROW(transactions(c, "/status", request), Error);
    balance = maxAmount;
    spec["name"] = "Second";
    EXPECT_THROW(transactions(c, "/prepare", spec), Error);
    spec.erase("idempotency_key");
    initTransactions(c);
    EXPECT_EQ(transactions(c, "/prepare", spec).at("transaction").at("nonce"), 1);
    sql(c.db, "UPDATE evm_intents SET expires_at=1 WHERE id=?", {first.at("id")});
    EXPECT_EQ(state(first).at("status"), "expired");
    EXPECT_EQ(transactions(c, "/prepare", spec).at("transaction").at("nonce"), 0);
    c.allowlist = {deployed};
    EXPECT_THROW(transactions(c, "/prepare", spec), Error);
}

TEST_F(ContractsTransactions, SignatureVerificationIncludesFullValueAndSender)
{
    spec["abi"] = J::array();
    spec["value"] = "1361129467683753853853498429727072845824";
    auto trans = transactions(c, "/prepare", spec).at("transaction");
    EXPECT_EQ(tx::verifySigned(trans, signedValue), hashHex(signedValue));
    EXPECT_THROW(tx::verifySigned(trans, raw), Error);
    trans["from"] = deployed;
    EXPECT_THROW(tx::verifySigned(trans, signedValue), Error);
    EXPECT_THROW(tx::verifySigned(trans, signedValue + "00"), Error);
    EXPECT_EQ(createAddress(sender, 0), deployed);
}

TEST_F(ContractsTransactions, InterruptedRelayRequiresMatchingAttemptAndExactSignedPayload)
{
    auto proposal = transactions(c, "/prepare", spec);
    J relay = {{"id", proposal.at("id")}, {"raw_tx", raw}};
    timeout = true;
    EXPECT_THROW(transactions(c, "/send", relay), Error);
    EXPECT_EQ(state(proposal).at("status"), "unknown");
    EXPECT_EQ(state(proposal).at("attempts"), 1);
    EXPECT_EQ(transactions(c, "/prepare", spec), proposal);
    spec.erase("idempotency_key");
    EXPECT_THROW(transactions(c, "/prepare", spec), Error);
    timeout = false;
    EXPECT_THROW(transactions(c, "/send", relay), Error);
    relay["retry_unknown"] = 2;
    EXPECT_THROW(transactions(c, "/send", relay), Error);
    relay["retry_unknown"] = 1;
    sql(c.db, "UPDATE evm_intents SET expires_at=1");
    EXPECT_EQ(transactions(c, "/send", relay).at("status"), "pending");
    include();
    syncLedger(c);
    EXPECT_EQ(transactions(c, "/send", relay).at("status"), "mined");
    EXPECT_EQ(sends, 2);
    EXPECT_EQ(state(proposal).at("attempts"), 2);
}

TEST_F(ContractsTransactions, RejectedAttemptReturnsToPrepared)
{
    auto proposal = transactions(c, "/prepare", spec);
    J relay = {{"id", proposal.at("id")}, {"raw_tx", raw}};
    reject = true;
    EXPECT_THROW(transactions(c, "/send", relay), Error);
    EXPECT_EQ(state(proposal).at("status"), "prepared");
    reject = false;
    EXPECT_EQ(transactions(c, "/send", relay).at("status"), "pending");
    EXPECT_EQ(state(proposal).at("attempts"), 2);
}

TEST_F(ContractsTransactions, ExternalReceiptChecksDepthAndCanonicalDeployment)
{
    c.confirmations = 1;
    spec["artifact_hash"] = forkHash;
    rememberCompilation(c,
                        {{"compiler", "test"},
                         {"artifact_hash", forkHash},
                         {"runtime_template", runtime},
                         {"abi", abi},
                         {"bytecode", spec.at("bytecode")}});
    auto proposal = transactions(c, "/prepare", spec);
    J confirm = {{"id", proposal.at("id")}, {"tx_hash", hash}};
    EXPECT_EQ(transactions(c, "/confirm", confirm).at("status"), "unknown");
    EXPECT_FALSE(state(proposal).contains("tx_hash"));
    include();
    transaction["gas"] = "0x1";
    EXPECT_THROW(transactions(c, "/confirm", confirm), Error);
    transaction["gas"] = "0xea60";
    receipt["contractAddress"] = sender;
    EXPECT_THROW(transactions(c, "/confirm", confirm), Error);
    receipt["contractAddress"] = deployed;
    EXPECT_EQ(transactions(c, "/confirm", confirm).at("status"), "included");
    EXPECT_THROW(deployment(c, deployed), Error);
    latest = 2;
    codeFailure = true;
    auto mined = transactions(c, "/confirm", confirm);
    EXPECT_EQ(mined.at("status"), "mined");
    EXPECT_EQ(mined.at("catalogue_status"), "failed");
    codeFailure = false;
    syncLedger(c);
    EXPECT_EQ(deployment(c, deployed).at("provenance").at("runtime_template_matches"), true);
    EXPECT_EQ(assertCatalogue(c).at("hash"), head);
    J call = {{"chain_id", 31337}, {"to", deployed}, {"method", "read"}};
    EXPECT_EQ(transactions(c, "/call", call).at("result"), J::array({"42"}));
    runtime = "0x00";
    EXPECT_THROW(transactions(c, "/call", call), Error);
    call["abi"] = abi;
    EXPECT_EQ(transactions(c, "/call", call).at("result"), J::array({"42"}));
    branch = forkHash;
    transaction = receipt = nullptr;
    pending = 0;
    EXPECT_THROW(assertCatalogue(c), Error);
    syncLedger(c);
    EXPECT_THROW(deployment(c, deployed), Error);
    EXPECT_EQ(state(proposal).at("status"), "orphaned");
    EXPECT_EQ(sends, 0);
}

TEST_F(ContractsTransactions, ReplacementRequiresPositiveCanonicalEvidence)
{
    auto proposal = transactions(c, "/prepare", spec);
    transactions(c, "/send", {{"id", proposal.at("id")}, {"raw_tx", raw}});
    include();
    receipt = nullptr;
    transaction["blockHash"] = nullptr;
    spec.erase("idempotency_key");
    spec["replace_id"] = proposal.at("id");
    auto next = transactions(c, "/prepare", spec).at("transaction");
    EXPECT_EQ(next.at("nonce"), 0);
    EXPECT_EQ(next.at("max_fee_per_gas"), "28");
    EXPECT_EQ(next.at("max_priority_fee_per_gas"), "3");
    EXPECT_THROW(transactions(c, "/prepare", spec), Error);
    transaction = nullptr;
    syncLedger(c);
    EXPECT_EQ(state(proposal).at("status"), "unknown");
    replacement = {{"hash", forkHash}, {"nonce", "0x0"}, {"from", sender}, {"blockHash", head}};
    syncLedger(c);
    EXPECT_EQ(state(proposal).at("status"), "replaced");
    EXPECT_EQ(assertCatalogue(c).at("hash"), head);
}

TEST_F(ContractsTransactions, DiskJournalRestoresIndependentDecisionsAndRejectsMismatches)
{
    namespace fs = std::filesystem;
    struct Storage
    {
        fs::path directory;
        ~Storage()
        {
            std::error_code ec;
            fs::remove_all(directory, ec);
        }
    };
    fs::path directory =
        fs::path(DECENTRALISED_ART_TEST_BINARY_DIR) / ("tx-restore-" + tx::hex(crypto::randomBytes(12)));
    ASSERT_TRUE(fs::create_directory(directory));
    Storage cleanup {directory};
    fs::permissions(directory, fs::perms::owner_all);
    const auto primary = (directory / "main.sqlite").string();
    const auto journal = (directory / "independent.sqlite").string();
    auto open = [&](bool startup)
    {
        ASSERT_EQ(sqlite3_close(c.db), SQLITE_OK);
        c.db = nullptr;
        ASSERT_EQ(sqlite3_open(primary.c_str(), &c.db), SQLITE_OK);
        sql(c.db, "PRAGMA trusted_schema=OFF; PRAGMA foreign_keys=ON");
        if (startup)
        {
            initTransactions(c);
            initGraph(c);
        }
        c.relay = true;
        attachRecovery(c, journal, startup);
    };
    open(true);
    auto proposal = transactions(c, "/prepare", spec);
    EXPECT_EQ(row(c.db, "SELECT seq FROM evm_lineage"), row(c.db, "SELECT seq FROM guard.safe_state"));
    open(false);
    transactions(c, "/send", {{"id", proposal.at("id")}, {"raw_tx", raw}});
    include();
    syncLedger(c);
    EXPECT_EQ(state(proposal).at("status"), "mined");
    EXPECT_EQ(row(c.db, "SELECT count(*) AS n FROM guard.safe_evm_contracts").at("n"), 1);
    EXPECT_EQ(row(c.db, "SELECT count(*) AS n FROM guard.safe_evm_recovery").at("n"), 0);
    ASSERT_EQ(sqlite3_close(c.db), SQLITE_OK);
    c.db = nullptr;
    ASSERT_EQ(sqlite3_open(primary.c_str(), &c.db), SQLITE_OK);
    sql(c.db, "DELETE FROM evm_contracts; DELETE FROM evm_attempts; UPDATE evm_lineage SET seq=0");
    open(true);
    EXPECT_FALSE(c.relay);
    EXPECT_EQ(deployment(c, deployed).at("tx_hash"), hash);
    EXPECT_EQ(state(proposal).at("attempts"), 1);
    expectBlocked("recovery_blocked");
    const auto ack = approval({{sender, 1}});
    pending = 0;
    reconcileRestore(c, {}, ack);
    expectBlocked("recovery_blocked");
    pending = 1;
    reconcileRestore(c, {}, nullptr);
    expectBlocked("recovery_blocked");
    reconcileRestore(c, {}, ack);
    expectBlocked("relay_disabled");
    open(true);
    EXPECT_TRUE(c.relay);
    EXPECT_EQ(transactions(c, "/prepare", spec), proposal);
    EXPECT_EQ(sends, 1);
    c.project = "another";
    EXPECT_THROW(open(true), Error);
    c.project = "unit_test";
    fs::permissions(journal, fs::perms::group_read, fs::perm_options::add);
    EXPECT_THROW(open(true), std::runtime_error);
    ASSERT_EQ(sqlite3_close(c.db), SQLITE_OK);
    c.db = nullptr;
    ASSERT_EQ(sqlite3_open(":memory:", &c.db), SQLITE_OK);
}

class ContractsRecovery : public ContractsTransactions
{
protected:
    const std::filesystem::path directory =
        std::filesystem::path(DECENTRALISED_ART_TEST_BINARY_DIR) / ("tx-ack-" + tx::hex(crypto::randomBytes(12)));

    void SetUp() override
    {
        ContractsTransactions::SetUp();
        ASSERT_TRUE(std::filesystem::create_directory(directory));
        std::filesystem::permissions(directory, std::filesystem::perms::owner_all);
        c.chainId = 1;
        c.genesisHash = head;
        c.startBlock = 1;
        c.rpc = [mock = c.rpc](const string& method, const J& params) -> J
        {
            if (method == "eth_chainId") return "0x1";
            if (method == "eth_getBlockByNumber" && params[0] == "0x0") return {{"number", "0x0"}, {"hash", head}};
            return mock(method, params);
        };
        c.reference = c.rpc;
    }

    void TearDown() override
    {
        EXPECT_EQ(sends, 0);
        ContractsTransactions::TearDown();
        std::error_code ec;
        std::filesystem::remove_all(directory, ec);
    }

    void reopen(bool relay = false)
    {
        ASSERT_EQ(sqlite3_close(c.db), SQLITE_OK);
        c.db = nullptr;
        ASSERT_EQ(sqlite3_open((directory / "main.sqlite").string().c_str(), &c.db), SQLITE_OK);
        initTransactions(c);
        initGraph(c);
        initHistory(c);
        c.relay = relay;
        attachRecovery(c, (directory / "independent.sqlite").string(), true);
    }

    void restore()
    {
        sql(c.db, "INSERT INTO evm_restore VALUES(1)");
        reopen();
        expectBlocked("recovery_blocked");
    }

    void fullRestore()
    {
        c.profileEnabled = true;
        c.allowlist = {sender};
        reopen();
        sql(c.db, "INSERT INTO evm_history_blocks VALUES(1,1,?,?,0,100)", {head, head});
        sql(c.db, "INSERT INTO evm_graph_tip VALUES(1,1,?)", {head});
        restore();
    }

    void unresolved()
    {
        const J payload = {{"transaction", {{"from", sender}, {"nonce", 0}}}};
        sql(c.db, "INSERT INTO evm_intents VALUES('unknown',1,100,?,?)", {payload.dump(), hash});
        sql(c.db, "INSERT INTO evm_outcomes VALUES ('unknown','unknown',NULL,0)");
    }
};

TEST_F(ContractsRecovery, UnmarkedPreHoldPrimaryCannotBypassRecovery)
{
    c.receiptsOnly = true;
    reopen();
    const auto prior = row(c.db, "SELECT seq FROM evm_lineage").at("seq").get<int64_t>();
    restore();
    const auto first = row(c.db, "SELECT seq,hold FROM evm_lineage");
    EXPECT_EQ(first.at("seq"), prior + 1);
    EXPECT_EQ(row(c.db, "SELECT seq FROM guard.safe_state").at("seq"), prior + 1);
    // The pre-restore snapshot had identical decision rows, no hold and an older sequence.
    sql(c.db, "UPDATE evm_lineage SET seq=?,hold=NULL", {prior});
    reopen(true);
    expectBlocked("recovery_blocked");
    const auto second = row(c.db, "SELECT seq,hold FROM evm_lineage");
    EXPECT_NE(first.at("hold"), second.at("hold"));
    EXPECT_EQ(second.at("seq"), prior + 2);
    EXPECT_EQ(row(c.db, "SELECT seq FROM guard.safe_state").at("seq"), prior + 2);
    reopen();
    EXPECT_EQ(row(c.db, "SELECT seq,hold FROM evm_lineage"), second);
    EXPECT_EQ(row(c.db, "SELECT seq FROM guard.safe_state").at("seq"), prior + 2);
}

TEST_F(ContractsRecovery, AckIsBoundToOneChallengeAndCannotEnableRelay)
{
    fullRestore();
    const std::set<string> pt {deployed};
    const auto ack = approval({{sender, 0}, {deployed, 0}});
    for (const string field : {"project", "uuid", "hold", "chain_id", "pt_reconciled", "mcp_reconciled", "nonces"})
    {
        auto wrong = ack;
        wrong[field] = false;
        reconcileRestore(c, pt, wrong);
        expectBlocked("recovery_blocked");
    }
    reconcileRestore(c, pt, approval({{sender, 0}}));
    reconcileRestore(c, {sender}, approval({{sender, 0}}));
    reconcileRestore(c, pt, approval({{sender, 0}, {deployed, 1}}));
    expectBlocked("recovery_blocked");
    c.relay = true;
    reconcileRestore(c, pt, ack);
    expectBlocked("recovery_blocked");
    reopen(true);
    expectBlocked("recovery_blocked");
    EXPECT_EQ(approval(ack.at("nonces")), ack);
    const auto before = row(c.db, "SELECT seq FROM evm_lineage").at("seq").get<int64_t>();
    sql(c.db, "CREATE TEMP TRIGGER fail_release BEFORE UPDATE ON guard.safe_state "
              "BEGIN SELECT RAISE(ABORT,'interrupted'); END");
    EXPECT_THROW(reconcileRestore(c, pt, ack), std::runtime_error);
    expectBlocked("recovery_blocked");
    reopen();
    reconcileRestore(c, pt, ack);
    expectBlocked("relay_disabled");
    EXPECT_EQ(row(c.db, "SELECT seq FROM evm_lineage").at("seq"), before + 1);
    EXPECT_EQ(row(c.db, "SELECT seq FROM guard.safe_state").at("seq"), before + 1);
    reopen();
    expectBlocked("relay_disabled");
    reopen(true);
    EXPECT_TRUE(c.relay);
    // Replaying the pre-ACK primary, even without an explicit restore marker, must reissue the challenge.
    sql(c.db, "UPDATE evm_lineage SET seq=?,hold=?", {before, ack.at("hold")});
    reopen(true);
    EXPECT_NE(approval(ack.at("nonces")).at("hold"), ack.at("hold"));
    reconcileRestore(c, pt, ack);
    expectBlocked("recovery_blocked");
}

TEST_F(ContractsRecovery, AckRequiresStableCanonicalTipBothNonceViewsAndSettledDecisions)
{
    fullRestore();
    const auto ack = approval({{sender, 0}});
    branch = forkHash;
    reconcileRestore(c, {}, ack);
    expectBlocked("recovery_blocked");
    branch = head;
    c.reference = [mock = c.rpc](const string& method, const J& params) -> J
    {
        if (method == "eth_getTransactionCount" && params[1] == "pending") return "0x1";
        return mock(method, params);
    };
    reconcileRestore(c, {}, ack);
    expectBlocked("recovery_blocked");
    c.reference = [this, mock = c.rpc](const string& method, const J& params) -> J
    {
        if (method == "eth_getTransactionCount" && params[1] == "pending") branch = forkHash;
        return mock(method, params);
    };
    reconcileRestore(c, {}, ack);
    EXPECT_EQ(branch, forkHash);
    expectBlocked("recovery_blocked");
    branch = head;
    c.reference = c.rpc;
    unresolved();
    restore();
    reconcileRestore(c, {}, approval({{sender, 0}}));
    expectBlocked("recovery_blocked");
}

TEST_F(ContractsRecovery, OnDemandAcknowledgesOnlyEmptyWriterStateOffline)
{
    c.receiptsOnly = true;
    c.rpc = c.reference = [](const string& method, const J&) -> J
    {
        ADD_FAILURE() << "Unexpected RPC " << method;
        return nullptr;
    };
    reopen();
    restore();
    const auto ack = approval(J::object());
    reconcileRestore(c, {sender}, ack, true);
    reconcileRestore(c, {}, approval({{sender, 0}}), true);
    c.allowlist = {sender};
    reconcileRestore(c, {}, ack, true);
    expectBlocked("recovery_blocked");
    c.allowlist.clear();
    reopen();
    reconcileRestore(c, {}, ack, true);
    expectBlocked("relay_disabled");
    reopen();
    expectBlocked("relay_disabled");
    restore();
    reconcileRestore(c, {}, ack, true);
    expectBlocked("recovery_blocked");
    unresolved();
    restore();
    reconcileRestore(c, {}, approval(J::object()), true);
    expectBlocked("recovery_blocked");
}
} // namespace
} // namespace dcn::contracts
