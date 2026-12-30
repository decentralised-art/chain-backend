#include "unit-tests.hpp"

#include "fake_eth_node.hpp"

#include <array>
#include <filesystem>
#include <string>
#include <vector>

#ifndef DECENTRALISED_ART_TEST_SOLC_PATH
    #error "DECENTRALISED_ART_TEST_SOLC_PATH is not defined"
#endif

#ifndef DECENTRALISED_ART_TEST_PT_PATH
    #error "DECENTRALISED_ART_TEST_PT_PATH is not defined"
#endif

using namespace dcn;
using namespace dcn::tests;
using namespace dcn::tests::events_harness;
using namespace dcn::tests::fake_eth;

namespace
{
    std::filesystem::path solcPath()
    {
        return std::filesystem::path(DECENTRALISED_ART_TEST_SOLC_PATH);
    }

    std::filesystem::path ptPath()
    {
        return std::filesystem::path(DECENTRALISED_ART_TEST_PT_PATH);
    }

    server::RouteArg kindArg(const std::string & kind)
    {
        return server::RouteArg(
            server::RouteArgDef(server::RouteArgType::string, server::RouteArgRequirement::required),
            kind);
    }

    http::Request postRequest(const std::string & path, const std::string & token, const json & body)
    {
        http::Request request;
        request.setMethod(http::Method::POST)
               .setPath(http::URL(path))
               .setVersion("HTTP/1.1")
               .setBody(body.dump());
        if(!token.empty())
        {
            request.setHeader(http::Header::Authorization, std::format("Bearer {}", token));
        }
        return request;
    }

    json bodyOf(const http::Response & response)
    {
        return json::parse(response.getBody(), nullptr, false);
    }

    std::filesystem::path makeStorage(const std::filesystem::path & root)
    {
        const auto storage = root / "storage";
        for(const char * kind : {"connectors", "transformations", "conditions"})
        {
            std::filesystem::create_directories(storage / kind / "build");
        }
        return storage;
    }

    registry::EntitySource chainSource()
    {
        registry::EntitySource source;
        source.source_id = std::format("eip155:{}:{}", CHAIN_ID, REGISTRY_ADDRESS);
        source.chain_namespace = std::format("eip155:{}", CHAIN_ID);
        source.chain_id = CHAIN_ID;
        source.registry_address = REGISTRY_ADDRESS;
        return source;
    }

    http::Request makeExecuteRequest(const std::string & connector_name)
    {
        return postRequest("/execute", "", json{
            {"connector_name", connector_name},
            {"particles_count", 3},
            {"dynamic_ri", json::object()}});
    }
}

// ---------------------------------------------------------------------------
// Local entity names
// ---------------------------------------------------------------------------

TEST_F(UnitTest, API_AdmitLocalEntityName_RefusesInvalidAndChainAuthoredNames)
{
    asio::io_context io_context;
    registry::Registry registry(io_context);
    auto node = std::make_shared<FakeNode>();
    const ChainAccess chain_access{
        .client = makeClient(node),
        .registry = *evmc::from_hex<chain::Address>(REGISTRY_ADDRESS),
        .runner = RUNNER_ADDRESS};

    const auto invalid = runAwaitable(
        io_context, admitLocalEntityName(registry, &chain_access, pt::EntityKind::TRANSFORMATION, "has space"));
    ASSERT_TRUE(invalid.has_value());
    EXPECT_EQ(invalid->getCode(), http::Code::BadRequest);

    // Without a chain only the projected registry is asked.
    EXPECT_FALSE(runAwaitable(
        io_context, admitLocalEntityName(registry, nullptr, pt::EntityKind::TRANSFORMATION, "Free")).has_value());
    EXPECT_FALSE(runAwaitable(
        io_context, admitLocalEntityName(registry, &chain_access, pt::EntityKind::TRANSFORMATION, "Free")).has_value());

    // The live registry already holds it, although the projector has not caught up.
    node->contains_entity = true;
    const auto live = runAwaitable(
        io_context, admitLocalEntityName(registry, &chain_access, pt::EntityKind::TRANSFORMATION, "Taken"));
    ASSERT_TRUE(live.has_value());
    EXPECT_EQ(live->getCode(), http::Code::Conflict);

    // A live check that cannot complete refuses the name rather than risk a collision.
    node->contains_entity = false;
    node->contains_error = rpc::RpcError{.kind = rpc::RpcError::Kind::TRANSPORT, .code = -32603, .message = "internal error"};
    const auto unavailable = runAwaitable(
        io_context, admitLocalEntityName(registry, &chain_access, pt::EntityKind::TRANSFORMATION, "Unknown"));
    ASSERT_TRUE(unavailable.has_value());
    EXPECT_EQ(unavailable->getCode(), http::Code::ServiceUnavailable);
}

TEST_F(UnitTest, API_AdmitLocalEntityName_RefusesANameProjectedFromAChain)
{
    asio::io_context io_context;
    registry::Registry registry(io_context);

    TransformationRecord record;
    record.set_author(chain::addressToHex(makeAddressFromByte(0x42)));
    record.mutable_transformation()->set_name("OnChain");
    ASSERT_TRUE(runAwaitable(io_context, registry.addTransformationVersion(chainSource(), makeAddressFromByte(0x61), record)));

    const auto refused = runAwaitable(
        io_context, admitLocalEntityName(registry, nullptr, pt::EntityKind::TRANSFORMATION, "OnChain"));
    ASSERT_TRUE(refused.has_value());
    EXPECT_EQ(refused->getCode(), http::Code::Conflict);

    // Names are per kind: a condition may use it.
    EXPECT_FALSE(runAwaitable(
        io_context, admitLocalEntityName(registry, nullptr, pt::EntityKind::CONDITION, "OnChain")).has_value());
}

// ---------------------------------------------------------------------------
// Publication routes
// ---------------------------------------------------------------------------

TEST_F(UnitTest, API_PublishConfirm_ValidatesRouteAuthenticationAndBody)
{
    asio::io_context io_context;
    auth::AuthManager auth_manager(io_context);
    auto node = std::make_shared<FakeNode>();
    const publish::Publisher publisher(makeClient(node), makeManifest());

    const chain::Address author = makeAddressFromByte(0x42);
    const std::string token = auth_manager.generateAccessToken(author);
    const json body{{"name", "PubTx"}, {"content_hash", hexBytes(0xAA, 32)}, {"tx_hash", hexBytes(0x99, 32)}};

    const auto confirm = [&](const std::string & kind, const std::string & request_token, const json & request_body,
                             const publish::Publisher * target)
    {
        return runAwaitable(io_context, POST_publishConfirm(
            postRequest("/publish/" + kind, request_token, request_body), {kindArg(kind)}, {}, auth_manager, target));
    };

    EXPECT_EQ(confirm("transformation", token, body, nullptr).getCode(), http::Code::Forbidden);
    EXPECT_EQ(confirm("widget", token, body, &publisher).getCode(), http::Code::NotFound);
    EXPECT_EQ(confirm("transformation", "", body, &publisher).getCode(), http::Code::Unauthorized);

    json bad_name = body;
    bad_name["name"] = "../escape";
    EXPECT_EQ(confirm("transformation", token, bad_name, &publisher).getCode(), http::Code::BadRequest);

    json bad_hash = body;
    bad_hash["content_hash"] = "0x1234";
    EXPECT_EQ(confirm("transformation", token, bad_hash, &publisher).getCode(), http::Code::BadRequest);

    json no_tx = body;
    no_tx.erase("tx_hash");
    EXPECT_EQ(confirm("transformation", token, no_tx, &publisher).getCode(), http::Code::BadRequest);
}

TEST_F(UnitTest, API_PublishConfirm_AnswersPendingUntilTheRegistryEventIsMined)
{
    asio::io_context io_context;
    auth::AuthManager auth_manager(io_context);
    auto node = std::make_shared<FakeNode>();
    const publish::Publisher publisher(makeClient(node), makeManifest());

    const chain::Address author = makeAddressFromByte(0x42);
    const std::string token = auth_manager.generateAccessToken(author);
    const std::string tx_hash = hexBytes(0x99, 32);
    const evmc::bytes32 content_hash = bytes32OfFill(0xAA);
    const json body{{"name", "PubTx"}, {"content_hash", chain::bytes32ToHex(content_hash)}, {"tx_hash", tx_hash}};

    const auto confirm = [&]()
    {
        return runAwaitable(io_context, POST_publishConfirm(
            postRequest("/publish/transformation", token, body), {kindArg("transformation")}, {}, auth_manager, &publisher));
    };

    const auto pending = confirm();
    ASSERT_EQ(pending.getCode(), http::Code::Accepted) << pending.getBody();
    EXPECT_EQ(bodyOf(pending)["status"], "pending");
    EXPECT_EQ(bodyOf(pending)["tx_hash"], tx_hash);

    node->receipt = makeTransformationAddedReceipt(
        tx_hash, "PubTx", author, content_hash);
    const auto mined = confirm();
    ASSERT_EQ(mined.getCode(), http::Code::Created) << mined.getBody();
    const json result = bodyOf(mined);
    EXPECT_EQ(result["status"], "mined");
    EXPECT_EQ(result["kind"], "transformation");
    EXPECT_EQ(result["block_number"], 99);
    EXPECT_EQ(result["author"], chain::addressToHex(author));
    EXPECT_EQ(result["address"], hexAddress(0x55));
}

// The server relays only the author's signature over exactly what it rebuilds from the author's
// local definition, as /prepare does: the same publication, from the same creation code.
TEST_F(UnitTest, API_PublishSend_ForwardsOnlyTheAuthorsSignedRebuildOfTheirLocalEntity)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath())) << std::format("Missing Solidity compiler at '{}'", solcPath().string());
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts")) << std::format("Missing PT contracts at '{}'", (ptPath() / "contracts").string());

    const auto paths = makeTempEventsPaths("api_publish_send");
    const auto storage = makeStorage(paths.root);

    asio::io_context io_context;
    registry::Registry registry(io_context);
    auth::AuthManager auth_manager(io_context);
    evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    io_context.run();

    const auto author = makeAuthorSigner();
    TransformationRecord record;
    record.set_author(chain::addressToHex(author->address()));
    record.mutable_transformation()->set_name("PubTx");
    record.mutable_transformation()->set_sol_src("return x;");
    ASSERT_TRUE(runAwaitable(io_context, loader::deployTransformation(evm_instance, registry, record, storage)).has_value());
    const auto prepared = runAwaitable(io_context, loader::prepareTransformationPublication(evm_instance, record, storage));
    ASSERT_TRUE(prepared.has_value());

    auto node = std::make_shared<FakeNode>();
    const publish::Publisher publisher(makeClient(node), makeManifest());
    config::Config cfg;
    cfg.storage_path = storage;

    publish::Transaction transaction = makePublicationTransaction(prepared->publication);
    transaction.data = pt::encodePublishCall(prepared->creation_code, prepared->publication);
    const std::string raw = signTransaction(*author, transaction);
    const json body{
        {"name", "PubTx"},
        {"content_hash", chain::bytes32ToHex(prepared->publication.content_hash)},
        {"raw_tx", raw}};
    const std::string token = auth_manager.generateAccessToken(author->address());

    const auto send = [&](const std::string & kind, const std::string & request_token, const json & request_body,
                          const publish::Publisher * target)
    {
        return runAwaitable(io_context, POST_publishSend(
            postRequest("/publish/" + kind + "/send", request_token, request_body),
            {kindArg(kind)}, {}, auth_manager, evm_instance, target, cfg));
    };
    const auto sendBody = [&](const json & request_body) { return send("transformation", token, request_body, &publisher); };
    const auto sendSigned = [&](const publish::Transaction & candidate)
    {
        json signed_body = body;
        signed_body["raw_tx"] = signTransaction(*author, candidate);
        return sendBody(signed_body);
    };

    // Route, authentication and body.
    EXPECT_EQ(send("transformation", token, body, nullptr).getCode(), http::Code::Forbidden);
    EXPECT_EQ(send("widget", token, body, &publisher).getCode(), http::Code::NotFound);
    EXPECT_EQ(send("transformation", "", body, &publisher).getCode(), http::Code::Unauthorized);
    json bad_hash = body;
    bad_hash["content_hash"] = "0x1234";
    EXPECT_EQ(sendBody(bad_hash).getCode(), http::Code::BadRequest);
    json no_raw = body;
    no_raw.erase("raw_tx");
    EXPECT_EQ(sendBody(no_raw).getCode(), http::Code::BadRequest);
    json garbage = body;
    garbage["raw_tx"] = "0x02c0";
    EXPECT_EQ(sendBody(garbage).getCode(), http::Code::BadRequest);

    // Only the author's own local entity is rebuilt, at the content hash the author prepared.
    json never_created = body;
    never_created["name"] = "NeverCreated";
    EXPECT_EQ(sendBody(never_created).getCode(), http::Code::NotFound);
    const std::string other_token = auth_manager.generateAccessToken(makeAddressFromByte(0x43));
    EXPECT_EQ(send("transformation", other_token, body, &publisher).getCode(), http::Code::Forbidden);
    json other_content = body;
    other_content["content_hash"] = wordOfFill(0x11);
    EXPECT_EQ(sendBody(other_content).getCode(), http::Code::Conflict);

    // The named publication with creation code the server does not build is not relayed.
    publish::Transaction other_code = transaction;
    other_code.data = pt::encodePublishCall(std::vector<std::uint8_t>{0x60, 0x00, 0x60, 0x00, 0xF3}, prepared->publication);
    EXPECT_EQ(sendSigned(other_code).getCode(), http::Code::BadRequest);
    EXPECT_TRUE(node->sent_raw_transactions.empty());

    const auto sent = sendBody(body);
    ASSERT_EQ(sent.getCode(), http::Code::Accepted) << sent.getBody();
    EXPECT_EQ(bodyOf(sent)["status"], "pending");
    EXPECT_EQ(bodyOf(sent)["tx_hash"], publish::transactionHash(raw));
    ASSERT_EQ(node->sent_raw_transactions.size(), 1u);
    EXPECT_EQ(node->sent_raw_transactions.front(), raw);

    // A used account nonce is resolved by preparing again.
    node->send_error = rpc::RpcError{.kind = rpc::RpcError::Kind::EXECUTION, .code = -32000, .message = "nonce too low"};
    EXPECT_EQ(sendBody(body).getCode(), http::Code::Conflict);
}

TEST_F(UnitTest, API_PublishPrepare_RebuildsTheCallersLocalEntityIntoAnAuthorPaidTransaction)
{
    ASSERT_TRUE(std::filesystem::exists(solcPath())) << std::format("Missing Solidity compiler at '{}'", solcPath().string());
    ASSERT_TRUE(std::filesystem::exists(ptPath() / "contracts")) << std::format("Missing PT contracts at '{}'", (ptPath() / "contracts").string());

    const auto paths = makeTempEventsPaths("api_publish_prepare");
    const auto storage = makeStorage(paths.root);

    asio::io_context io_context;
    registry::Registry registry(io_context);
    auth::AuthManager auth_manager(io_context);
    evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    io_context.run();

    const chain::Address author = makeAddressFromByte(0x42);
    TransformationRecord record;
    record.set_author(chain::addressToHex(author));
    record.mutable_transformation()->set_name("PubTx");
    record.mutable_transformation()->set_sol_src("return x;");
    ASSERT_TRUE(runAwaitable(io_context, loader::deployTransformation(evm_instance, registry, record, storage)).has_value());

    auto node = std::make_shared<FakeNode>();
    node->code = "0x";
    const publish::Publisher publisher(makeClient(node), makeManifest());
    config::Config cfg;
    cfg.storage_path = storage;

    const auto prepareWith = [&](const chain::Address & caller, const json & request_body)
    {
        const std::string token = auth_manager.generateAccessToken(caller);
        return runAwaitable(io_context, POST_publishPrepare(
            postRequest("/publish/transformation/prepare", token, request_body),
            {kindArg("transformation")}, {}, auth_manager, evm_instance, &publisher, cfg, registry));
    };
    const auto prepare = [&](const chain::Address & caller, const std::string & name)
    {
        return prepareWith(caller, json{{"name", name}});
    };

    const auto prepared = prepare(author, "PubTx");
    ASSERT_EQ(prepared.getCode(), http::Code::OK) << prepared.getBody();
    const json body = bodyOf(prepared);
    EXPECT_EQ(body["status"], "prepared");
    const auto artifact = runAwaitable(io_context,GET_artifact(http::Request{},
        {kindArg(body["content_hash"].get<std::string>())},{},registry));
    ASSERT_EQ(artifact.getCode(),http::Code::OK);
    EXPECT_EQ(pt::artifactContentHash(artifact.getBody()),body["content_hash"].get<std::string>());
    EXPECT_TRUE(pt::decodeArtifactBundle(artifact.getBody()));
    const auto missing_artifact = runAwaitable(io_context,GET_artifact(http::Request{},
        {kindArg(chain::bytes32ToHex(evmc::bytes32{}))},{},registry));
    EXPECT_EQ(missing_artifact.getCode(),http::Code::NotFound);
    EXPECT_EQ(body["transaction"]["from"], chain::addressToHex(author));
    EXPECT_EQ(body["transaction"]["to"], REGISTRY_ADDRESS);
    EXPECT_EQ(body["transaction"]["chainId"], "0x1");
    EXPECT_EQ(body["transaction"]["gas"], "0x2bf20");
    EXPECT_TRUE(body["transaction"]["data"].get<std::string>().starts_with("0x"));
    EXPECT_FALSE(body.contains("publication_nonce"));
    // A browser wallet picks its own nonce and fees.
    EXPECT_FALSE(body.contains("signing"));

    // A relay adds what an offline signer needs to complete the transaction.
    const auto relayed = prepareWith(author, json{{"name", "PubTx"}, {"relay", true}});
    ASSERT_EQ(relayed.getCode(), http::Code::OK) << relayed.getBody();
    const json signing = bodyOf(relayed)["signing"];
    EXPECT_EQ(signing["type"], "0x2");
    EXPECT_EQ(signing["nonce"], "0x7");
    EXPECT_EQ(signing["maxFeePerGas"], "0xd09dc300");          // 2 x 1 gwei base fee + 1.5 gwei tip
    EXPECT_EQ(signing["maxPriorityFeePerGas"], "0x59682f00");  // 1.5 gwei
    EXPECT_EQ(signing["value"], "0x0");
    EXPECT_EQ(prepareWith(author, json{{"name", "PubTx"}, {"relay", "yes"}}).getCode(), http::Code::BadRequest);

    // The server sent nothing.
    EXPECT_TRUE(node->sent_raw_transactions.empty());

    // Only the author can publish it, and only what exists locally can be rebuilt.
    EXPECT_EQ(prepare(makeAddressFromByte(0x43), "PubTx").getCode(), http::Code::Forbidden);
    EXPECT_EQ(prepare(author, "NeverCreated").getCode(), http::Code::NotFound);

    // The registry already holds exactly this publication: there is nothing to send.
    node->contains_entity = true;
    node->entity_content_hash = body["content_hash"].get<std::string>();
    const auto published = prepare(author, "PubTx");
    ASSERT_EQ(published.getCode(), http::Code::OK) << published.getBody();
    EXPECT_EQ(bodyOf(published)["status"], "published");

    // Something else under the name is a conflict.
    node->entity_content_hash = wordOfFill(0x11);
    EXPECT_EQ(prepare(author, "PubTx").getCode(), http::Code::Conflict);

    // The same publication sent by another account holds the name for that account.
    node->entity_content_hash = body["content_hash"].get<std::string>();
    node->entity_author = wordOfAddress(hexAddress(0x43));
    const auto copied = prepare(author, "PubTx");
    EXPECT_EQ(copied.getCode(), http::Code::Conflict) << copied.getBody();
}

// ---------------------------------------------------------------------------
// Execution
// ---------------------------------------------------------------------------

TEST_F(UnitTest, API_Execute_RunsTheConnectorAsAGasCappedEthCallOnTheRunner)
{
    asio::io_context io_context;

    auto node = std::make_shared<FakeNode>();
    std::string runner_answer = "particles";
    node->call_override = [&runner_answer](const json & request) -> std::string
    {
        if(chain::normalizeHex(request.at("params").at(0).value("to", "")) != RUNNER_ADDRESS) return {};
        if(runner_answer == "particles")
        {
            return rpcResult(request, encodeGenWithPathsResult({{7, 8, 9}}, {"/ChainConnector:0"}));
        }

        std::vector<std::uint8_t> revert;
        if(runner_answer == "condition")
        {
            revert = chain::constructSelector("ConditionNotMet(bytes32)");
            revert.resize(revert.size() + 32, 0);
        }
        else if(runner_answer == "missing")
        {
            revert = chain::constructSelector("RunnerConnectorMissing()");
        }
        else if(runner_answer == "arguments")
        {
            revert = chain::constructSelector("ArgumentCountMismatch()");
        }
        else
        {
            revert = chain::constructSelector("Error(string)");
            const auto reason = pt::abi::encodeTuple({pt::abi::stringComponent(runner_answer)});
            revert.insert(revert.end(), reason.begin(), reason.end());
        }
        return rpcError(request, 3, "execution reverted", chain::bytesToHex(revert));
    };
    const ChainAccess chain_access{
        .client = makeClient(node),
        .registry = *evmc::from_hex<chain::Address>(REGISTRY_ADDRESS),
        .runner = RUNNER_ADDRESS,
        .execute_max_gas = 1'000'000,
        .execute_block_tag = "safe"};

    // No login: the request carries no Authorization header.
    const auto execute = [&](const ChainAccess * access)
    {
        return runAwaitable(io_context, POST_execute(makeExecuteRequest("ChainConnector"), {}, {}, access));
    };

    // The chain answers alone: this server's registry knows nothing about the connector.
    const auto response = execute(&chain_access);
    ASSERT_EQ(response.getCode(), http::Code::OK) << response.getBody();
    const json body = bodyOf(response);
    EXPECT_EQ(body["particles"], json::parse(R"([{"path":"/ChainConnector:0","data":[7,8,9]}])"));

    // The answer names the block it came from: the configured tag resolved to one block,
    // and the call pinned to that block's hash.
    EXPECT_EQ(node->requested_blocks.back(), "safe");
    EXPECT_EQ(body["block_number"], node->head_block);
    EXPECT_EQ(body["block_hash"], hexBytes(0x31, 32));
    EXPECT_EQ(body["runner"], RUNNER_ADDRESS);
    EXPECT_EQ(body["registry"], REGISTRY_ADDRESS);

    // One eth_call of Runner.genWithPaths, at exactly that block and bounded by the configured gas.
    ASSERT_EQ(node->calls.size(), 1u);
    for(const json & call : node->calls)
    {
        EXPECT_EQ(call.at(1).at("blockHash"), hexBytes(0x31, 32));
        EXPECT_EQ(call.at(1).at("requireCanonical"), true);
        EXPECT_EQ(call.at(0).at("gas"), "0xf4240");
        // The runner holds no registry: the call names the one to look the connector up in.
        EXPECT_EQ(call.at(0).at("data").get<std::string>().substr(10, 64), wordOfAddress(REGISTRY_ADDRESS).substr(2));
    }
    EXPECT_TRUE(node->calls.front().at(0).at("data").get<std::string>().starts_with(
        selectorOf("genWithPaths(address,string,uint32,(uint32,uint32,uint32)[])")));

    // A PT error is the connector refusing the request.
    runner_answer = "condition";
    const auto rejected = execute(&chain_access);
    EXPECT_EQ(rejected.getCode(), http::Code::BadRequest);
    EXPECT_NE(bodyOf(rejected)["message"].get<std::string>().find("Execution rejected"), std::string::npos);

    runner_answer = "arguments";
    const auto invalid_arguments = execute(&chain_access);
    EXPECT_EQ(invalid_arguments.getCode(), http::Code::BadRequest);
    EXPECT_NE(invalid_arguments.getBody().find("wrong number of arguments"), std::string::npos);

    // The configured registry does not hold the name.
    runner_answer = "missing";
    EXPECT_EQ(execute(&chain_access).getCode(), http::Code::NotFound);

    ChainAccess no_runner = chain_access;
    no_runner.runner.clear();
    EXPECT_EQ(execute(&no_runner).getCode(), http::Code::ServiceUnavailable);
    EXPECT_EQ(execute(nullptr).getCode(), http::Code::ServiceUnavailable);

    // Without the configured block there is no state to answer from.
    node->serve_block_tags = false;
    runner_answer = "particles";
    EXPECT_EQ(execute(&chain_access).getCode(), http::Code::ServiceUnavailable);
}

TEST_F(UnitTest, API_Simulate_ValidatesTheRequestAndRefusesUnavailableChainConnectors)
{
    asio::io_context io_context;
    registry::Registry registry(io_context);

    ASSERT_TRUE(std::filesystem::exists(solcPath())) << std::format("Missing Solidity compiler at '{}'", solcPath().string());
    evm::EVM evm_instance(io_context, EVMC_SHANGHAI, solcPath(), ptPath());
    io_context.run();
    config::Config cfg;

    // No login: the request carries no Authorization header.
    const auto simulate = [&](const json & body)
    {
        return runAwaitable(io_context, POST_simulate(
            postRequest("/simulate", "", body), {}, {}, registry, evm_instance, cfg));
    };

    // Without the in-process EVM event source, simulation is refused before anything else.
    EXPECT_EQ(simulate(json{{"connector_name", "Missing"}, {"particles_count", 1}}).getCode(), http::Code::Forbidden);
    cfg.chain_ingestion.use_local_evm_source = true;

    EXPECT_EQ(simulate(json{{"connector_name", "Any"}, {"particles_count", 0}}).getCode(), http::Code::BadRequest);
    EXPECT_EQ(simulate(json{{"connector_name", "Any"}, {"particles_count", 65537}}).getCode(), http::Code::BadRequest);

    json too_many = json{{"connector_name", "Any"}, {"particles_count", 1}, {"dynamic_ri", json::object()}};
    for(int position = 0; position <= 4096; ++position)
    {
        too_many["dynamic_ri"][std::to_string(position)] = json{{"start_point", 0}, {"transformation_shift", 0}};
    }
    EXPECT_EQ(simulate(too_many).getCode(), http::Code::BadRequest);

    EXPECT_EQ(simulate(json{{"connector_name", "Missing"}, {"particles_count", 1}}).getCode(), http::Code::NotFound);

    // A chain connector without stored creation code cannot be replayed.
    ConnectorRecord record;
    record.set_author(chain::addressToHex(makeAddressFromByte(0x42)));
    record.mutable_connector()->set_name("ChainOnly");
    record.mutable_connector()->add_dimensions();
    ASSERT_TRUE(runAwaitable(io_context, registry.addConnectorVersion(chainSource(), makeAddressFromByte(0x60), record)));
    EXPECT_EQ(simulate(json{{"connector_name", "ChainOnly"}, {"particles_count", 1}}).getCode(), http::Code::ServiceUnavailable);
}
