#include "unit-tests.hpp"

#include "events_test_harness.hpp"

#include <algorithm>
#include <format>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "fake_eth_node.hpp"

using namespace dcn;
using namespace dcn::tests;
using namespace dcn::tests::events_harness;
using namespace dcn::tests::fake_eth;

namespace
{
    const std::string OPERATOR_KEY =
        "0x4646464646464646464646464646464646464646464646464646464646464646";

    std::shared_ptr<publish::Signer> makeSigner()
    {
        const std::filesystem::path key_path = buildPath() / std::format("publish_tests_operator_{}.key", currentTestName());
        std::ofstream out(key_path, std::ios::trunc);
        out << OPERATOR_KEY;
        out.close();
        // Key files readable by anyone but their owner are refused.
        std::filesystem::permissions(
            key_path,
            std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
            std::filesystem::perm_options::replace);

        auto signer = publish::Signer::fromKeyFile(key_path);
        if(!signer) throw std::runtime_error(signer.error());
        return *signer;
    }

    std::string makeArtifactBytes(const pt::EntityKind kind, const std::string & name)
    {
        const auto bytes = pt::encodeArtifactBundle(pt::ArtifactBundle{
            .kind = kind,
            .name = name,
            .definition = {{"author", hexAddress(0x42)}, {"name", name}},
            // Only transformations and conditions carry source.
            .sol_src = kind == pt::EntityKind::CONNECTOR ? "" : "return x;",
            .generated_solidity = kind == pt::EntityKind::CONNECTOR ? "" : "contract Published {}",
            .pt_revision = chain::bytes32ToHex(chain::keccakString("PT sources")),
            .solc_version = "0.8.30"});
        if(!bytes) throw std::runtime_error(bytes.error());
        return *bytes;
    }

    publish::PublicationRequest makeTransformationRequest(const chain::Address & author)
    {
        publish::PublicationRequest request;
        request.publication.kind = pt::EntityKind::TRANSFORMATION;
        request.publication.name = "published_tx";
        request.author = author;
        request.publication.content_hash = pt::computeContentHash(
            makeArtifactBytes(pt::EntityKind::TRANSFORMATION, "published_tx"));
        request.creation_code = std::vector<std::uint8_t>{0x60, 0x00, 0x60, 0x00, 0xF3};
        return request;
    }

    publish::PublicationRequest makeConnectorRequest(const chain::Address & author)
    {
        publish::PublicationRequest request;
        request.publication.kind = pt::EntityKind::CONNECTOR;
        request.publication.name = "published_connector";
        request.author = author;
        request.publication.content_hash = pt::computeContentHash(
            makeArtifactBytes(pt::EntityKind::CONNECTOR, "published_connector"));
        Connector connector;
        connector.set_name("published_connector");
        auto * dimension = connector.add_dimensions();
        dimension->add_transformations()->set_name("dep_tx");
        dimension->add_transformations()->set_name("dep_ok");
        connector.set_condition_name("dep_cond");
        request.connector = connector;
        request.dependencies = {
            {.kind = pt::EntityKind::TRANSFORMATION, .name = "dep_tx", .content_hash = wordOfFill(0x33)},
            {.kind = pt::EntityKind::CONDITION, .name = "dep_cond", .content_hash = wordOfFill(0x44)},
            {.kind = pt::EntityKind::TRANSFORMATION, .name = "dep_ok", .content_hash = wordOfFill(0x22)}};
        for(const auto & dependency : request.dependencies)
            request.dependency_addresses.emplace(pt::DependencyKey{dependency.kind, dependency.name}, makeAddressFromByte(0x55));
        request.dependency_code.emplace(makeAddressFromByte(0x55), std::vector<std::uint8_t>{0x60, 0x01});
        request.connector_implementation_code = {0x60, 0x02};

        return request;
    }

    publish::PublicationClaim claimFor(const chain::Address & author)
    {
        return publish::PublicationClaim{
            .kind = pt::EntityKind::TRANSFORMATION,
            .name = "published_tx",
            .author = author,
            .content_hash = chain::bytes32ToHex(bytes32OfFill(0xAA))};
    }

    publish::Transaction sampleTransaction()
    {
        return publish::Transaction{
            .chain_id = 11155111,
            .nonce = 7,
            .max_priority_fee_per_gas = 1'500'000'000,
            .max_fee_per_gas = 30'000'000'000,
            .gas_limit = 210'000,
            .to = evmc::from_hex<chain::Address>(REGISTRY_ADDRESS).value(),
            .value = 0,
            .data = std::vector<std::uint8_t>{0xAB, 0xCD}
        };
    }

    std::vector<std::uint8_t> withoutLeadingZeros(const std::span<const std::uint8_t> word)
    {
        const auto first = std::ranges::find_if(word, [](const std::uint8_t b) { return b != 0; });
        return std::vector<std::uint8_t>(first, word.end());
    }

    // The twelve RLP items of a signed type-2 transaction, to build variants from.
    std::vector<std::vector<std::uint8_t>> signedFields(
        const publish::Transaction & transaction,
        const std::span<const std::uint8_t> signature)
    {
        return {
            publish::rlp::encodeUint(transaction.chain_id),
            publish::rlp::encodeUint(transaction.nonce),
            publish::rlp::encodeUint(transaction.max_priority_fee_per_gas),
            publish::rlp::encodeUint(transaction.max_fee_per_gas),
            publish::rlp::encodeUint(transaction.gas_limit),
            publish::rlp::encodeBytes(std::span<const std::uint8_t>(transaction.to->bytes, 20)),
            publish::rlp::encodeUint(transaction.value),
            publish::rlp::encodeBytes(transaction.data),
            publish::rlp::encodeList({}),
            publish::rlp::encodeUint(signature[64] - 27u),
            publish::rlp::encodeBytes(withoutLeadingZeros(signature.subspan(0, 32))),
            publish::rlp::encodeBytes(withoutLeadingZeros(signature.subspan(32, 32)))};
    }

    std::string rawOf(const std::vector<std::vector<std::uint8_t>> & fields)
    {
        std::vector<std::uint8_t> raw{0x02};
        const std::vector<std::uint8_t> body = publish::rlp::encodeList(fields);
        raw.insert(raw.end(), body.begin(), body.end());
        return chain::bytesToHex(raw);
    }

    // n - s for the secp256k1 group order n: the other valid `s` of the same signature.
    std::vector<std::uint8_t> negateScalar(const std::span<const std::uint8_t> scalar)
    {
        const auto order =
            evmc::from_hex("0xFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEBAAEDCE6AF48A03BBFD25E8CD0364141").value();
        std::vector<std::uint8_t> out(32, 0);
        int borrow = 0;
        for(int i = 31; i >= 0; --i)
        {
            int difference = static_cast<int>(order[i]) - static_cast<int>(scalar[i]) - borrow;
            borrow = difference < 0 ? 1 : 0;
            if(difference < 0) difference += 256;
            out[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(difference);
        }
        return out;
    }

    publish::PublicationClaim relayClaim(const pt::Publication & publication, const chain::Address & author)
    {
        return publish::PublicationClaim{
            .kind = publication.kind,
            .name = publication.name,
            .author = author,
            .content_hash = chain::bytes32ToHex(publication.content_hash)};
    }

    // Compiler output for both implementations and the proxy they share.
    struct DeployArtifacts
    {
        std::filesystem::path registry_impl_bin;
        std::filesystem::path runner_impl_bin;
        std::filesystem::path proxy_bin;
    };

    DeployArtifacts writeDeployArtifacts(const std::filesystem::path & dir)
    {
        std::filesystem::create_directories(dir);
        const DeployArtifacts artifacts{
            .registry_impl_bin = dir / "RegistryBase.bin",
            .runner_impl_bin = dir / "Runner.bin",
            .proxy_bin = dir / "PTContractProxy.bin"};
        for(const auto & path : {artifacts.registry_impl_bin, artifacts.runner_impl_bin, artifacts.proxy_bin})
        {
            std::ofstream(path, std::ios::trunc) << "6000600055\n";
        }
        return artifacts;
    }

    // The field payloads of a raw type-2 transaction. decodeSignedTransaction refuses
    // contract creations, which are exactly what a deployment sends.
    std::vector<std::vector<std::uint8_t>> rawTransactionFields(const std::string & raw_hex)
    {
        const auto raw = evmc::from_hex(raw_hex).value();
        std::size_t pos = 1;  // past the type byte
        const auto readLength = [&]()
        {
            const std::uint8_t prefix = raw[pos];
            if(prefix < 0x80) return std::size_t{1};  // a single byte is its own payload
            ++pos;
            const std::uint8_t base = prefix >= 0xC0 ? 0xC0 : 0x80;
            if(prefix - base <= 55) return static_cast<std::size_t>(prefix - base);
            std::size_t length = 0;
            for(int width = prefix - base - 55; width > 0; --width) length = (length << 8) | raw[pos++];
            return length;
        };
        const std::size_t end = pos + readLength();
        std::vector<std::vector<std::uint8_t>> fields;
        while(pos < end)
        {
            const std::size_t length = readLength();
            fields.emplace_back(raw.begin() + pos, raw.begin() + pos + length);
            pos += length;
        }
        return fields;
    }

    publish::DeploymentManifest withoutRunner(publish::DeploymentManifest manifest)
    {
        manifest.runner.clear();
        manifest.runner_impl.clear();
        manifest.runner_impl_code_hash.clear();
        manifest.runner_tx.clear();
        return manifest;
    }
}

// ---------------------------------------------------------------------------
// RLP and transaction signing
// ---------------------------------------------------------------------------

TEST(PublishEthTx, RlpMatchesSpecVectors)
{
    const auto bytesOf = [](const std::string & text)
    {
        return std::vector<std::uint8_t>(text.begin(), text.end());
    };

    const auto dog = bytesOf("dog");
    EXPECT_EQ(publish::rlp::encodeBytes(dog), (std::vector<std::uint8_t>{0x83, 'd', 'o', 'g'}));
    EXPECT_EQ(publish::rlp::encodeBytes({}), (std::vector<std::uint8_t>{0x80}));

    // RLP integers are minimal big-endian and zero is the empty string.
    EXPECT_EQ(publish::rlp::encodeUint(0), (std::vector<std::uint8_t>{0x80}));
    EXPECT_EQ(publish::rlp::encodeUint(15), (std::vector<std::uint8_t>{0x0F}));
    EXPECT_EQ(publish::rlp::encodeUint(1024), (std::vector<std::uint8_t>{0x82, 0x04, 0x00}));

    EXPECT_EQ(publish::rlp::encodeList({}), (std::vector<std::uint8_t>{0xC0}));

    const std::vector<std::vector<std::uint8_t>> cat_dog{
        publish::rlp::encodeBytes(bytesOf("cat")),
        publish::rlp::encodeBytes(bytesOf("dog"))};
    EXPECT_EQ(
        publish::rlp::encodeList(cat_dog),
        (std::vector<std::uint8_t>{0xC8, 0x83, 'c', 'a', 't', 0x83, 'd', 'o', 'g'}));

    // A 56-byte payload crosses into the long-form length prefix.
    const std::vector<std::uint8_t> long_payload(56, 0x7F);
    const auto encoded_long = publish::rlp::encodeBytes(long_payload);
    EXPECT_EQ(encoded_long.at(0), 0xB8);
    EXPECT_EQ(encoded_long.at(1), 56);
    EXPECT_EQ(encoded_long.size(), 58u);
}

TEST(PublishSigner, DerivesAddressAndProducesRecoverableSignatures)
{
    const auto signer = makeSigner();

    const evmc::bytes32 digest = chain::keccakString("publication digest");
    const auto signature = signer->signDigest(digest);
    ASSERT_TRUE(signature.has_value());
    ASSERT_EQ(signature->size(), 65u);
    EXPECT_TRUE(signature->at(64) == 27 || signature->at(64) == 28);

    const auto recovered = pt::recoverSigner(digest, *signature);
    ASSERT_TRUE(recovered.has_value());
    EXPECT_EQ(*recovered, signer->address());
}

TEST(PublishSigner, DeployerEnvironmentIsUnsetByDefault)
{
    const config::PublishConfig cfg;
    ASSERT_TRUE(cfg.deployer_key_env.empty());
    EXPECT_FALSE(publish::Signer::fromEnvironment(cfg.deployer_key_env).has_value());
}

TEST(PublishSigner, RejectsMalformedKeyMaterial)
{
    const std::filesystem::path key_path = buildPath() / "publish_tests_bad.key";
    std::ofstream out(key_path, std::ios::trunc);
    out << "0xdeadbeef";
    out.close();

    EXPECT_FALSE(publish::Signer::fromKeyFile(key_path).has_value());
    EXPECT_FALSE(publish::Signer::fromKeyFile(buildPath() / "publish_tests_missing.key").has_value());
}

TEST(PublishEthTx, SignedTransactionRecoversToTheSigner)
{
    const auto signer = makeSigner();

    const publish::Transaction transaction{
        .chain_id = 11155111,
        .nonce = 7,
        .max_priority_fee_per_gas = 1'500'000'000,
        .max_fee_per_gas = 30'000'000'000,
        .gas_limit = 210'000,
        .to = evmc::from_hex<chain::Address>(REGISTRY_ADDRESS).value(),
        .value = 0,
        .data = std::vector<std::uint8_t>{0xAB, 0xCD}
    };

    const evmc::bytes32 hash = publish::signingHash(transaction);
    const auto signature = signer->signDigest(hash);
    ASSERT_TRUE(signature.has_value());

    const auto recovered = pt::recoverSigner(hash, *signature);
    ASSERT_TRUE(recovered.has_value());
    EXPECT_EQ(*recovered, signer->address());

    const std::string raw = publish::encodeSignedTransaction(transaction, *signature);
    ASSERT_FALSE(raw.empty());
    // Type-2 envelope, followed by the RLP list of twelve fields.
    EXPECT_TRUE(raw.starts_with("0x02"));
    EXPECT_EQ(raw.substr(4, 1), "f");
    EXPECT_EQ(publish::transactionHash(raw).size(), 66u);

    // A different nonce must produce a different signing hash and a different raw form.
    publish::Transaction other = transaction;
    other.nonce = 8;
    EXPECT_NE(publish::signingHash(other), hash);
}

TEST(PublishEthTx, DecodesASignedTransactionAndRecoversItsSender)
{
    const auto signer = makeSigner();
    const publish::Transaction transaction = sampleTransaction();
    const std::string raw = signer->signTransaction(transaction).value();

    const auto decoded = publish::decodeSignedTransaction(raw);
    ASSERT_TRUE(decoded.has_value()) << (decoded ? "" : decoded.error());
    EXPECT_EQ(decoded->sender, signer->address());
    EXPECT_EQ(decoded->tx_hash, publish::transactionHash(raw));
    EXPECT_EQ(decoded->transaction.chain_id, transaction.chain_id);
    EXPECT_EQ(decoded->transaction.nonce, transaction.nonce);
    EXPECT_EQ(decoded->transaction.max_priority_fee_per_gas, transaction.max_priority_fee_per_gas);
    EXPECT_EQ(decoded->transaction.max_fee_per_gas, transaction.max_fee_per_gas);
    EXPECT_EQ(decoded->transaction.gas_limit, transaction.gas_limit);
    EXPECT_EQ(decoded->transaction.to, transaction.to);
    EXPECT_EQ(decoded->transaction.value, transaction.value);
    EXPECT_EQ(decoded->transaction.data, transaction.data);
}

TEST(PublishEthTx, RefusesEveryFormButTheCanonicalSignedTransaction)
{
    const auto signer = makeSigner();
    const publish::Transaction transaction = sampleTransaction();
    const std::vector<std::uint8_t> signature = signer->signDigest(publish::signingHash(transaction)).value();
    const std::vector<std::vector<std::uint8_t>> fields = signedFields(transaction, signature);
    const std::string raw = rawOf(fields);
    ASSERT_EQ(raw, signer->signTransaction(transaction).value());
    ASSERT_TRUE(publish::decodeSignedTransaction(raw).has_value());

    const auto refused = [](const std::string & candidate)
    {
        return !publish::decodeSignedTransaction(candidate).has_value();
    };
    const auto variant = [&](const std::size_t index, std::vector<std::uint8_t> item)
    {
        std::vector<std::vector<std::uint8_t>> copy = fields;
        copy[index] = std::move(item);
        return rawOf(copy);
    };

    EXPECT_TRUE(refused(""));
    EXPECT_TRUE(refused("0xzz"));
    EXPECT_TRUE(refused("0x01" + raw.substr(4)));             // another envelope type
    EXPECT_TRUE(refused(raw + "00"));                         // trailing byte
    EXPECT_TRUE(refused(raw.substr(0, raw.size() - 2)));      // truncated

    // An integer with a leading zero byte is a second encoding of the same value.
    const std::vector<std::uint8_t> padded_nonce{0x00, 0x07};
    EXPECT_TRUE(refused(variant(1, publish::rlp::encodeBytes(padded_nonce))));

    // A quantity wider than 64 bits.
    const std::vector<std::uint8_t> wide(9, 0x01);
    EXPECT_TRUE(refused(variant(0, publish::rlp::encodeBytes(wide))));

    // A contract creation has no recipient.
    EXPECT_TRUE(refused(variant(5, publish::rlp::encodeBytes({}))));

    // A non-empty access list.
    const std::vector<std::vector<std::uint8_t>> entry{
        publish::rlp::encodeBytes(std::vector<std::uint8_t>(20, 0x11)),
        publish::rlp::encodeList({})};
    const std::vector<std::vector<std::uint8_t>> access_list{publish::rlp::encodeList(entry)};
    EXPECT_TRUE(refused(variant(8, publish::rlp::encodeList(access_list))));

    // yParity is 0 or 1.
    EXPECT_TRUE(refused(variant(9, publish::rlp::encodeUint(2))));

    // Eleven fields.
    std::vector<std::vector<std::uint8_t>> short_fields = fields;
    short_fields.pop_back();
    EXPECT_TRUE(refused(rawOf(short_fields)));

    // The high-s twin of the signature recovers the same key but would give the same
    // transaction a second hash.
    std::vector<std::uint8_t> twin = signature;
    const std::vector<std::uint8_t> high_s = negateScalar(std::span<const std::uint8_t>(signature).subspan(32, 32));
    std::ranges::copy(high_s, twin.begin() + 32);
    twin[64] = signature[64] == 27 ? 28 : 27;
    EXPECT_TRUE(refused(publish::encodeSignedTransaction(transaction, twin)));
}

// The server starts only when the registry's connector implementation runs the ConnectorBase it
// compiled: chain connectors are verified and published against that code.
TEST(PtReads, ConnectorImplementationMustRunTheLocalConnectorBase)
{
    asio::io_context io_context;
    auto node = std::make_shared<FakeNode>();
    const std::vector<std::uint8_t> local{0x60, 0x01, 0x60, 0x02};
    node->code_by_address[hexAddress(0x66)] = chain::bytesToHex(local);
    const auto client = makeClient(node);

    EXPECT_TRUE(runAwaitable(io_context, rpc::verifyConnectorImplementation(*client, REGISTRY_ADDRESS, local)));

    // Another compiler or PT revision built the deployment's ConnectorBase.
    node->code_by_address[hexAddress(0x66)] = "0x60016003";
    const auto drifted = runAwaitable(io_context, rpc::verifyConnectorImplementation(*client, REGISTRY_ADDRESS, local));
    ASSERT_FALSE(drifted);
    EXPECT_NE(drifted.error().find(chain::bytes32ToHex(chain::keccakBytes(local.data(), local.size()))), std::string::npos);
    EXPECT_NE(drifted.error().find(hexAddress(0x66)), std::string::npos);
}

// The address commits to the registry, the kind and name (the registry key is the salt) and the
// creation code, which commits to the content; it is known before the transaction is sent.
TEST(PublishPublication, EntityAddressDependsOnEveryBoundField)
{
    const chain::Address registry = evmc::from_hex<chain::Address>(REGISTRY_ADDRESS).value();
    const publish::PublicationRequest request = makeTransformationRequest(makeAddressFromByte(0x42));
    const auto & publication = request.publication;

    const chain::Address address = pt::predictEntityAddress(registry, publication.kind, publication.name, request.creation_code);
    EXPECT_NE(address, chain::Address{});
    EXPECT_EQ(address, pt::predictEntityAddress(registry, publication.kind, publication.name, request.creation_code));
    EXPECT_NE(address, pt::predictEntityAddress(registry, publication.kind, "other", request.creation_code));
    EXPECT_NE(address, pt::predictEntityAddress(registry, pt::EntityKind::CONDITION, publication.name, request.creation_code));
    std::vector<std::uint8_t> other_code = request.creation_code;
    other_code.push_back(0x00);
    EXPECT_NE(address, pt::predictEntityAddress(registry, publication.kind, publication.name, other_code));
    EXPECT_NE(address, pt::predictEntityAddress(makeAddressFromByte(0xBA), publication.kind, publication.name, request.creation_code));
}

TEST(PublishPublication, DescribesRegistryCustomErrors)
{
    static constexpr const char * errors[][2] = {
        {"EmptyEntityName()", "name is empty"},
        {"ZeroContentHash()", "content hash is zero"},
        {"EmptyCreationCode()", "creation code is empty"},
        {"EntityDeploymentFailed()", "entity deployment failed"},
        {"EmptyRuntimeCode()", "entity has no runtime code"},
        {"EntityKindMismatch()", "entity kind mismatch"},
        {"EntityProtocolVersionMismatch()", "entity protocol version mismatch"},
        {"EntityNameMismatch()", "entity name mismatch"},
        {"EntityContentHashMismatch()", "entity content hash mismatch"},
        {"ZeroOwner()", "owner is zero"},
        {"NotOwner()", "Caller is not owner"},
        {"ZeroDimensions()", "dimensions is zero"},
        {"ConnectorDependencyMismatch()", "connector dependency is not the entity registered under its name"},
        {"ConnectorDefinitionMalformed()", "connector definition is malformed"},
        {"ConnectorTooLarge()", "connector definition exceeds the clone code size limit"},
        {"ConnectorTooDeep()", "connectors nest at most 256 levels"},
        {"InvalidScalarHashes()", "invalid scalar hashes"},
        {"ScalarIdOutOfRange()", "scalar id out of range"},
        {"ArgumentCountMismatch()", "wrong number of arguments"},
        {"InvalidParticlesCount()", "number of particles must be greater than 0"},
        {"RunnerConnectorMissing()", "cannot find connector"},
    };
    for(const auto & error : errors)
    {
        SCOPED_TRACE(error[0]);
        auto data = chain::constructSelector(error[0]);
        const auto decoded = parse::decodeBytes<pt::PTDeployError>(data);
        ASSERT_TRUE(decoded);
        EXPECT_EQ(decoded->kind, pt::PTDeployError::Kind::INVALID_INPUT);
        EXPECT_EQ(decoded->message, error[1]);
        const auto execution_error = parse::decodeBytes<pt::PTExecuteError>(data);
        ASSERT_TRUE(execution_error);
        if(std::string_view(error[0]) == "RunnerConnectorMissing()")
        {
            EXPECT_EQ(execution_error->kind, pt::PTExecuteError::Kind::CONNECTOR_MISSING);
        }
        else
        {
            EXPECT_EQ(execution_error->kind, pt::PTExecuteError::Kind::INVALID_INPUT);
            EXPECT_EQ(execution_error->message, error[1]);
        }
        EXPECT_EQ(publish::describeRevert(chain::bytesToHex(data)),
            std::format("transaction reverted: {}", error[1]));

        data.push_back(0);
        EXPECT_FALSE(parse::decodeBytes<pt::PTDeployError>(data));
        EXPECT_FALSE(parse::decodeBytes<pt::PTExecuteError>(data));
        data.resize(3);
        EXPECT_FALSE(parse::decodeBytes<pt::PTDeployError>(data));
    }
}

TEST(PublishPublication, ReadsExistingPublicationAtOnePinnedBlock)
{
    asio::io_context io;
    auto node=std::make_shared<FakeNode>();
    node->contains_entity=true;
    const auto entry=runAwaitable(io,rpc::readRegistryEntry(*makeClient(node),REGISTRY_ADDRESS,
        pt::EntityKind::TRANSFORMATION,"published_tx"));
    ASSERT_TRUE(entry);
    ASSERT_TRUE(*entry);
    // resolve, authorOf and identity, all at one block.
    ASSERT_EQ(node->calls.size(),3u);
    const auto block=node->calls.front().at(1);
    EXPECT_TRUE(block.is_object());
    for(const auto & call : node->calls) EXPECT_EQ(call.at(1),block);
    EXPECT_EQ((**entry).content_hash,node->entity_content_hash);
}

TEST(PublishPublication, DescribesARevertReason)
{
    std::vector<std::uint8_t> error = chain::constructSelector("Error(string)");
    const auto reason = pt::abi::encodeTuple({pt::abi::stringComponent("name taken")});
    error.insert(error.end(), reason.begin(), reason.end());

    EXPECT_EQ(publish::describeRevert(chain::bytesToHex(error)), "transaction reverted: name taken");
    EXPECT_EQ(publish::describeRevert("0x"), "transaction reverted");
    EXPECT_EQ(publish::describeRevert("0x12345678"), "transaction reverted: 0x12345678");
}

// ---------------------------------------------------------------------------
// Deployment manifest
// ---------------------------------------------------------------------------

TEST(PublishManifest, RoundTripsThroughDisk)
{
    const std::filesystem::path path = buildPath() / "publish_manifest_roundtrip.json";
    std::error_code ec;
    std::filesystem::remove(path, ec);

    const publish::DeploymentManifest manifest = makeManifest();
    ASSERT_TRUE(publish::writeManifest(path, manifest).has_value());

    const auto loaded = publish::readManifest(path);
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->chain_id, manifest.chain_id);
    EXPECT_EQ(loaded->registry, manifest.registry);
    EXPECT_EQ(loaded->runner, manifest.runner);
    EXPECT_EQ(loaded->registry_impl, manifest.registry_impl);
    EXPECT_EQ(loaded->registry_impl_code_hash, manifest.registry_impl_code_hash);
    EXPECT_EQ(loaded->deployment_block, manifest.deployment_block);
    EXPECT_EQ(loaded->protocol_version, manifest.protocol_version);
    EXPECT_EQ(loaded->owner, manifest.owner);

    // A registry without a runner is a complete manifest.
    ASSERT_TRUE(publish::writeManifest(path, withoutRunner(manifest)).has_value());
    const auto registry_only = publish::readManifest(path);
    ASSERT_TRUE(registry_only.has_value()) << (registry_only ? "" : registry_only.error());
    EXPECT_EQ(registry_only->registry, manifest.registry);
    EXPECT_TRUE(registry_only->runner.empty());
    EXPECT_TRUE(registry_only->runner_impl.empty());
    EXPECT_TRUE(registry_only->runner_impl_code_hash.empty());
    EXPECT_TRUE(registry_only->runner_tx.empty());

    auto omitted = json::parse(publish::formatManifest(withoutRunner(manifest)));
    for(const char * field : {"runner", "runner_impl", "runner_impl_code_hash", "runner_tx"}) omitted.erase(field);
    {
        std::ofstream output(path, std::ios::trunc);
        output << omitted.dump();
        ASSERT_TRUE(output.good());
    }
    const auto without_fields = publish::readManifest(path);
    ASSERT_TRUE(without_fields.has_value());
    EXPECT_TRUE(without_fields->runner.empty());
    EXPECT_TRUE(without_fields->runner_impl.empty());
    EXPECT_TRUE(without_fields->runner_impl_code_hash.empty());
    EXPECT_TRUE(without_fields->runner_tx.empty());
}

TEST(PublishManifest, RejectsIncompleteOrZeroFields)
{
    const std::filesystem::path path = buildPath() / "publish_manifest_invalid.json";

    publish::DeploymentManifest zero_owner = makeManifest();
    zero_owner.owner = chain::addressToHex(chain::Address{});
    ASSERT_TRUE(publish::writeManifest(path, zero_owner).has_value());
    EXPECT_FALSE(publish::readManifest(path).has_value());

    publish::DeploymentManifest no_chain = makeManifest();
    no_chain.chain_id = 0;
    ASSERT_TRUE(publish::writeManifest(path, no_chain).has_value());
    EXPECT_FALSE(publish::readManifest(path).has_value());

    publish::DeploymentManifest bad_hash = makeManifest();
    bad_hash.registry_impl_code_hash = "0x1234";
    ASSERT_TRUE(publish::writeManifest(path, bad_hash).has_value());
    EXPECT_FALSE(publish::readManifest(path).has_value());

    // The runner fields are all set or all empty.
    publish::DeploymentManifest partial_runner = makeManifest();
    partial_runner.runner_impl.clear();
    ASSERT_TRUE(publish::writeManifest(path, partial_runner).has_value());
    EXPECT_FALSE(publish::readManifest(path).has_value());

    publish::DeploymentManifest no_registry = makeManifest();
    no_registry.registry.clear();
    ASSERT_TRUE(publish::writeManifest(path, no_registry).has_value());
    EXPECT_FALSE(publish::readManifest(path).has_value());

    EXPECT_FALSE(publish::readManifest(buildPath() / "publish_manifest_missing.json").has_value());
}

TEST(PublishManifest, VerifiesLiveDeploymentAndRejectsDrift)
{
    asio::io_context io_context;
    auto node = std::make_shared<FakeNode>();
    node->implementation_by_proxy[REGISTRY_ADDRESS] = wordOfAddress(REGISTRY_IMPL_ADDRESS);
    node->implementation_by_proxy[RUNNER_ADDRESS] = wordOfAddress(RUNNER_IMPL_ADDRESS);

    publish::DeploymentManifest manifest = makeManifest();
    // The fake node reports the same code for every address, so pin the manifest hashes to it.
    const auto code_bytes = evmc::from_hex(node->code).value();
    const std::string code_hash =
        chain::bytes32ToHex(chain::keccakBytes(code_bytes.data(), code_bytes.size()));
    manifest.registry_impl_code_hash = code_hash;
    manifest.runner_impl_code_hash = code_hash;

    const auto verified = runAwaitable(io_context, publish::verifyDeployment(*makeClient(node), manifest));
    EXPECT_TRUE(verified.has_value()) << (verified ? "" : verified.error());

    // A proxy pointing somewhere the manifest does not pin must be refused.
    node->implementation_by_proxy[REGISTRY_ADDRESS] = wordOfAddress(hexAddress(0x01));
    EXPECT_FALSE(runAwaitable(io_context, publish::verifyDeployment(*makeClient(node), manifest)).has_value());

    // So must an upgrade owner other than the pinned one.
    node->implementation_by_proxy[REGISTRY_ADDRESS] = wordOfAddress(REGISTRY_IMPL_ADDRESS);
    node->owner_word = wordOfAddress(hexAddress(0x78));
    EXPECT_FALSE(runAwaitable(io_context, publish::verifyDeployment(*makeClient(node), manifest)).has_value());

    // So must a runner proxy that drifted.
    node->owner_word = wordOfAddress(hexAddress(0x77));
    node->implementation_by_proxy[RUNNER_ADDRESS] = wordOfAddress(hexAddress(0x01));
    EXPECT_FALSE(runAwaitable(io_context, publish::verifyDeployment(*makeClient(node), manifest)).has_value());

    // A manifest without a runner verifies its registry alone.
    const auto registry_only = runAwaitable(
        io_context, publish::verifyDeployment(*makeClient(node), withoutRunner(manifest)));
    EXPECT_TRUE(registry_only.has_value()) << (registry_only ? "" : registry_only.error());
}

TEST(PublishManifest, VerifiesAnAddressOnlyRunner)
{
    asio::io_context io_context;
    auto node = std::make_shared<FakeNode>();

    EXPECT_TRUE(runAwaitable(io_context, rpc::verifyPtRunner(*makeClient(node), RUNNER_ADDRESS)).has_value());

    node->call_override = [](const json & request)
    {
        return rpcResult(request, wordOfFill(0x00));
    };
    EXPECT_FALSE(runAwaitable(io_context, rpc::verifyPtRunner(*makeClient(node), RUNNER_ADDRESS)).has_value());
}

// ---------------------------------------------------------------------------
// Publisher: preparation
// ---------------------------------------------------------------------------

TEST(PublishPublisher, PreparesAnUnsignedTransactionTheAuthorSends)
{
    asio::io_context io_context;
    auto node = std::make_shared<FakeNode>();
    publish::Publisher publisher(makeClient(node), makeManifest());

    node->code = "0x";
    const chain::Address author = makeAddressFromByte(0x42);
    const publish::PublicationRequest request = makeTransformationRequest(author);

    const auto prepared = runAwaitable(io_context, publisher.prepare(request));
    ASSERT_TRUE(prepared.has_value()) << (prepared ? "" : prepared.error().message);

    EXPECT_EQ(prepared->from, chain::addressToHex(author));
    EXPECT_EQ(prepared->to, REGISTRY_ADDRESS);
    EXPECT_EQ(prepared->chain_id, CHAIN_ID);
    EXPECT_EQ(prepared->gas, 180'000u);   // estimate plus 20% headroom
    EXPECT_EQ(prepared->content_hash, chain::bytes32ToHex(request.publication.content_hash));

    // The calldata is the factory call for exactly this publication, sent by its author.
    const pt::Publication expected = request.publication;
    EXPECT_EQ(prepared->data, chain::bytesToHex(pt::encodePublishCall(request.creation_code, expected)));
    EXPECT_EQ(prepared->entity_address, chain::addressToHex(pt::predictEntityAddress(
        evmc::from_hex<chain::Address>(REGISTRY_ADDRESS).value(), expected.kind, expected.name, request.creation_code)));

    // The server never sends anything itself.
    EXPECT_TRUE(node->sent_raw_transactions.empty());
}

TEST(PublishPublisher, ReportsADeterministicRevertBeforeTheAuthorPays)
{
    asio::io_context io_context;
    auto node = std::make_shared<FakeNode>();
    node->estimate_error = rpc::RpcError{
        .kind = rpc::RpcError::Kind::EXECUTION,
        .code = 3,
        .message = "execution reverted"};
    node->code = "0x";
    publish::Publisher publisher(makeClient(node), makeManifest());

    const auto result = runAwaitable(
        io_context, publisher.prepare(makeTransformationRequest(makeAddressFromByte(0x42))));
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, publish::PublishError::Kind::REVERTED);
}

TEST(PublishPublisher, ConnectorDependenciesMustBeTheArtifactsOnTheTargetRegistry)
{
    asio::io_context io_context;
    auto node = std::make_shared<FakeNode>();
    node->content_hash_by_name["dep_tx"] = wordOfFill(0x00);        // not registered
    node->content_hash_by_name["dep_cond"] = wordOfFill(0x11);      // registered, other content
    node->content_hash_by_name["dep_ok"] = wordOfFill(0x22);
    node->code = "0x";
    publish::Publisher publisher(makeClient(node), makeManifest());

    const chain::Address author = makeAddressFromByte(0x42);
    publish::PublicationRequest request = makeConnectorRequest(author);

    const auto result = runAwaitable(io_context, publisher.prepare(request));
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, publish::PublishError::Kind::CONFLICT);
    EXPECT_EQ(result.error().missing, (std::vector<std::string>{"dep_tx"}));
    EXPECT_EQ(result.error().mismatched, (std::vector<std::string>{"dep_cond"}));

    // With every dependency in place the connector publication names them by their registered
    // addresses, and its address is the clone of the implementation with the built args.
    node->content_hash_by_name["dep_tx"] = wordOfFill(0x33);
    node->content_hash_by_name["dep_cond"] = wordOfFill(0x44);
    node->code_by_address[chain::addressToHex(makeAddressFromByte(0x55))] = "0x6001";
    node->code_by_address[chain::addressToHex(makeAddressFromByte(0x66))] = "0x6002";
    const auto prepared = runAwaitable(io_context, publisher.prepare(request));
    ASSERT_TRUE(prepared.has_value()) << (prepared ? "" : prepared.error().message);

    EXPECT_EQ(std::ranges::count_if(node->code_requests, [](const json & params)
    {
        return params[0] == chain::addressToHex(makeAddressFromByte(0x55));
    }), 1);

    pt::DependencyAddresses addresses;
    for(const auto & key : connectorDependencies(*request.connector)) addresses.emplace(key, makeAddressFromByte(0x55));
    const auto definition = encodeConnectorDefinition(*request.connector, addresses);
    ASSERT_TRUE(definition);
    EXPECT_EQ(prepared->data, chain::bytesToHex(pt::encodePublishConnectorCall(
        request.publication, definition->bytes, definition->dependency_names)));
    const auto clone = pt::connectorCloneCode(makeAddressFromByte(0x66), node->connector_build_args);
    EXPECT_EQ(prepared->entity_address, chain::addressToHex(pt::predictEntityAddress(
        *evmc::from_hex<chain::Address>(makeManifest().registry), request.publication.kind, request.publication.name, clone)));

    // A matching self-reported identity cannot substitute different executable code.
    node->code_by_address[chain::addressToHex(makeAddressFromByte(0x55))] = "0x6003";
    const auto spoofed = runAwaitable(io_context, publisher.prepare(request));
    ASSERT_FALSE(spoofed);
    EXPECT_EQ(spoofed.error().kind, publish::PublishError::Kind::CONFLICT);
    EXPECT_EQ(spoofed.error().mismatched.size(), 3u);
    node->code_by_address[chain::addressToHex(makeAddressFromByte(0x55))] = "0x6001";
    request.dependency_code.clear();
    EXPECT_FALSE(runAwaitable(io_context, publisher.prepare(request)));

    // A connector without its definition cannot be prepared.
    request.connector.reset();
    const auto without_definition = runAwaitable(io_context, publisher.prepare(request));
    ASSERT_FALSE(without_definition.has_value());
    EXPECT_EQ(without_definition.error().kind, publish::PublishError::Kind::INVALID);
}

TEST(PublishPublisher, FindsAnIdenticalPublicationAndRefusesAForeignOrCopiedOne)
{
    asio::io_context io_context;
    auto node = std::make_shared<FakeNode>();
    publish::Publisher publisher(makeClient(node), makeManifest());

    publish::PublicationRequest request = makeTransformationRequest(makeAddressFromByte(0x42));
    request.publication.content_hash = bytes32OfFill(0xAA);

    const auto unregistered = runAwaitable(io_context, publisher.findPublished(request.publication, request.author));
    ASSERT_TRUE(unregistered.has_value());
    EXPECT_FALSE(unregistered->has_value());

    node->contains_entity = true;
    const auto existing = runAwaitable(io_context, publisher.findPublished(request.publication, request.author));
    ASSERT_TRUE(existing.has_value());
    ASSERT_TRUE(existing->has_value());
    EXPECT_TRUE((*existing)->already_published);
    EXPECT_EQ((*existing)->entity_address, hexAddress(0x55));
    EXPECT_EQ((*existing)->author, hexAddress(0x42));

    // The same publication sent by another account is theirs on the registry, not the caller's.
    node->entity_author = wordOfAddress(hexAddress(0x43));
    const auto copied = runAwaitable(io_context, publisher.findPublished(request.publication, request.author));
    ASSERT_FALSE(copied.has_value());
    EXPECT_EQ(copied.error().kind, publish::PublishError::Kind::CONFLICT);
    EXPECT_NE(copied.error().message.find(hexAddress(0x43)), std::string::npos) << copied.error().message;
    node->entity_author = wordOfAddress(hexAddress(0x42));

    node->entity_content_hash = wordOfFill(0x11);
    const auto foreign = runAwaitable(io_context, publisher.findPublished(request.publication, request.author));
    ASSERT_FALSE(foreign.has_value());
    EXPECT_EQ(foreign.error().kind, publish::PublishError::Kind::CONFLICT);
}

// ---------------------------------------------------------------------------
// Publisher: confirmation
// ---------------------------------------------------------------------------

TEST(PublishPublisher, ConfirmsTheRegistryEventOfTheAuthorsTransaction)
{
    asio::io_context io_context;
    auto node = std::make_shared<FakeNode>();
    publish::Publisher publisher(makeClient(node), makeManifest());

    const chain::Address author = makeAddressFromByte(0x42);
    const std::string tx_hash = hexBytes(0x99, 32);
    node->receipt = makeTransformationAddedReceipt(tx_hash, "published_tx", author, bytes32OfFill(0xAA));

    const auto result = runAwaitable(io_context, publisher.confirm(claimFor(author), tx_hash));
    ASSERT_TRUE(result.has_value()) << (result ? "" : result.error().message);
    EXPECT_EQ(result->tx_hash, tx_hash);
    EXPECT_EQ(result->block_number, 99);
    EXPECT_EQ(result->entity_address, hexAddress(0x55));
    EXPECT_EQ(result->author, chain::addressToHex(author));
}

TEST(PublishPublisher, ConfirmationRejectsEvidenceOfAnythingElse)
{
    asio::io_context io_context;
    auto node = std::make_shared<FakeNode>();
    publish::Publisher publisher(makeClient(node), makeManifest());

    const chain::Address author = makeAddressFromByte(0x42);
    const std::string tx_hash = hexBytes(0x99, 32);

    // A log from another contract is not evidence that the registry registered anything.
    node->receipt = makeTransformationAddedReceipt(tx_hash, "published_tx", author, bytes32OfFill(0xAA), hexAddress(0x01));
    const auto foreign_log = runAwaitable(io_context, publisher.confirm(claimFor(author), tx_hash));
    ASSERT_FALSE(foreign_log.has_value());
    EXPECT_EQ(foreign_log.error().kind, publish::PublishError::Kind::INVALID);

    // Neither is an event whose hashes describe a different publication.
    node->receipt = makeTransformationAddedReceipt(tx_hash, "published_tx", author, bytes32OfFill(0x01));
    const auto wrong_hashes = runAwaitable(io_context, publisher.confirm(claimFor(author), tx_hash));
    ASSERT_FALSE(wrong_hashes.has_value());
    EXPECT_EQ(wrong_hashes.error().kind, publish::PublishError::Kind::INVALID);

    // Nor one registering the name for someone else.
    node->receipt = makeTransformationAddedReceipt(tx_hash, "published_tx", makeAddressFromByte(0x43), bytes32OfFill(0xAA));
    const auto other_author = runAwaitable(io_context, publisher.confirm(claimFor(author), tx_hash));
    ASSERT_FALSE(other_author.has_value());
    EXPECT_EQ(other_author.error().kind, publish::PublishError::Kind::INVALID);

    const auto not_a_hash = runAwaitable(io_context, publisher.confirm(claimFor(author), "0x1234"));
    ASSERT_FALSE(not_a_hash.has_value());
    EXPECT_EQ(not_a_hash.error().kind, publish::PublishError::Kind::INVALID);
}

TEST(PublishPublisher, ConfirmationReportsPendingAndRevertedTransactions)
{
    asio::io_context io_context;
    auto node = std::make_shared<FakeNode>();
    publish::Publisher publisher(makeClient(node), makeManifest());

    const chain::Address author = makeAddressFromByte(0x42);
    const std::string tx_hash = hexBytes(0x99, 32);

    // No receipt yet: the outcome is unknown, and asking again is the status check.
    const auto pending = runAwaitable(io_context, publisher.confirm(claimFor(author), tx_hash));
    ASSERT_FALSE(pending.has_value());
    EXPECT_EQ(pending.error().kind, publish::PublishError::Kind::PENDING);
    EXPECT_EQ(pending.error().tx_hash, tx_hash);

    node->receipt = json{
        {"status", "0x0"},
        {"transactionHash", tx_hash},
        {"blockNumber", "0x63"},
        {"blockHash", hexBytes(0x41, 32)},
        {"gasUsed", "0x5208"},
        {"logs", json::array()}
    };
    const auto reverted = runAwaitable(io_context, publisher.confirm(claimFor(author), tx_hash));
    ASSERT_FALSE(reverted.has_value());
    EXPECT_EQ(reverted.error().kind, publish::PublishError::Kind::REVERTED);
}

TEST(PublishPublisher, PreparesTheAccountNonceAndFeesOnlyForARelay)
{
    asio::io_context io_context;
    auto node = std::make_shared<FakeNode>();
    node->code = "0x";
    publish::Publisher publisher(makeClient(node), makeManifest());
    const chain::Address author = makeAddressFromByte(0x42);

    // A browser wallet chooses its own nonce and fees.
    const auto for_wallet = runAwaitable(io_context, publisher.prepare(makeTransformationRequest(author)));
    ASSERT_TRUE(for_wallet.has_value()) << (for_wallet ? "" : for_wallet.error().message);
    EXPECT_FALSE(for_wallet->signing.has_value());

    const auto for_relay = runAwaitable(io_context, publisher.prepare(makeTransformationRequest(author), true));
    ASSERT_TRUE(for_relay.has_value()) << (for_relay ? "" : for_relay.error().message);
    ASSERT_TRUE(for_relay->signing.has_value());
    EXPECT_EQ(for_relay->signing->nonce, node->tx_count);
    EXPECT_EQ(for_relay->signing->max_priority_fee_per_gas, node->priority_fee);
    EXPECT_EQ(for_relay->signing->max_fee_per_gas, node->base_fee * 2 + node->priority_fee);
    EXPECT_TRUE(node->sent_raw_transactions.empty());
}

TEST(PublishPublisher, SendsTheAuthorsSignedPublicationThroughTheProvider)
{
    asio::io_context io_context;
    auto node = std::make_shared<FakeNode>();
    publish::Publisher publisher(makeClient(node), makeManifest());

    const auto author = makeAuthorSigner();
    const pt::Publication publication = makeRelayedPublication("relayed_tx");
    const std::string raw = signTransaction(*author, makePublicationTransaction(publication));

    const auto sent = runAwaitable(io_context, publisher.send(makeRelayedRequest(publication, author->address()), raw));
    ASSERT_TRUE(sent.has_value()) << (sent ? "" : sent.error().message);
    EXPECT_EQ(*sent, publish::transactionHash(raw));
    ASSERT_EQ(node->sent_raw_transactions.size(), 1u);
    EXPECT_EQ(node->sent_raw_transactions.front(), raw);

    // Confirmation then proceeds exactly as for a transaction a wallet sent.
    node->receipt = makeTransformationAddedReceipt(
        *sent, publication.name, author->address(), publication.content_hash);
    const auto confirmed = runAwaitable(io_context, publisher.confirm(relayClaim(publication, author->address()), *sent));
    ASSERT_TRUE(confirmed.has_value()) << (confirmed ? "" : confirmed.error().message);
    EXPECT_EQ(confirmed->tx_hash, *sent);
}

TEST(PublishPublisher, SendRefusesAnythingButExactlyTheAuthorsPublication)
{
    using Kind = publish::PublishError::Kind;

    asio::io_context io_context;
    auto node = std::make_shared<FakeNode>();
    publish::Publisher publisher(makeClient(node), makeManifest());

    const auto author = makeAuthorSigner();
    const pt::Publication publication = makeRelayedPublication("relayed_tx");
    const publish::Transaction transaction = makePublicationTransaction(publication);

    const publish::PublicationRequest request = makeRelayedRequest(publication, author->address());
    const auto refusal = [&](const publish::PublicationRequest & candidate_request, const publish::Transaction & candidate)
        -> std::optional<Kind>
    {
        const auto result = runAwaitable(io_context, publisher.send(candidate_request, signTransaction(*author, candidate)));
        if(result) return std::nullopt;
        return result.error().kind;
    };

    // Signed by the author, but sent by a caller claiming it as their own.
    publish::PublicationRequest other_caller = request;
    other_caller.author = makeAddressFromByte(0x43);
    EXPECT_EQ(refusal(other_caller, transaction), Kind::FORBIDDEN);

    publish::Transaction other_chain = transaction;
    other_chain.chain_id = 5;
    EXPECT_EQ(refusal(request, other_chain), Kind::INVALID);

    publish::Transaction other_contract = transaction;
    other_contract.to = makeAddressFromByte(0xBA);
    EXPECT_EQ(refusal(request, other_contract), Kind::INVALID);

    publish::Transaction with_value = transaction;
    with_value.value = 1;
    EXPECT_EQ(refusal(request, with_value), Kind::INVALID);

    publish::Transaction other_call = transaction;
    other_call.data = chain::constructSelector("changeOwner(address)");
    EXPECT_EQ(refusal(request, other_call), Kind::INVALID);

    // A publication other than the one the server builds for the request.
    publish::PublicationRequest renamed = request;
    renamed.publication.name = "other_tx";
    EXPECT_EQ(refusal(renamed, transaction), Kind::INVALID);
    publish::PublicationRequest other_content = request;
    other_content.publication.content_hash = bytes32OfFill(0x11);
    EXPECT_EQ(refusal(other_content, transaction), Kind::INVALID);
    publish::PublicationRequest other_kind = request;
    other_kind.publication.kind = pt::EntityKind::CONDITION;
    EXPECT_EQ(refusal(other_kind, transaction), Kind::INVALID);

    // The named publication, deployed from creation code other than the server's build.
    publish::Transaction other_code = transaction;
    other_code.data = pt::encodePublishCall(std::vector<std::uint8_t>{0x60, 0x01, 0x60, 0x00, 0xF3}, publication);
    EXPECT_EQ(refusal(request, other_code), Kind::INVALID);
    publish::Transaction trailing = transaction;
    trailing.data.push_back(0x00);
    EXPECT_EQ(refusal(request, trailing), Kind::INVALID);

    // Too little gas to succeed would still cost the author.
    publish::Transaction low_gas = transaction;
    low_gas.gas_limit = node->gas_estimate - 1;
    EXPECT_EQ(refusal(request, low_gas), Kind::INVALID);

    node->estimate_error = rpc::RpcError{
        .kind = rpc::RpcError::Kind::EXECUTION,
        .code = 3,
        .message = "execution reverted"};
    EXPECT_EQ(refusal(request, transaction), Kind::REVERTED);
    node->estimate_error.reset();

    const auto malformed = runAwaitable(io_context, publisher.send(request, "0x1234"));
    ASSERT_FALSE(malformed.has_value());
    EXPECT_EQ(malformed.error().kind, Kind::INVALID);

    EXPECT_TRUE(node->sent_raw_transactions.empty());
}

TEST(PublishPublisher, SendMapsTheProvidersAnswers)
{
    using Kind = publish::PublishError::Kind;

    asio::io_context io_context;
    auto node = std::make_shared<FakeNode>();
    publish::Publisher publisher(makeClient(node), makeManifest());

    const auto author = makeAuthorSigner();
    const pt::Publication publication = makeRelayedPublication("relayed_tx");
    const std::string raw = signTransaction(*author, makePublicationTransaction(publication));
    const std::string tx_hash = publish::transactionHash(raw);

    const auto sendAgainst = [&](const int code, const std::string & message)
    {
        node->send_error = rpc::RpcError{.kind = rpc::RpcError::Kind::EXECUTION, .code = code, .message = message};
        return runAwaitable(io_context, publisher.send(makeRelayedRequest(publication, author->address()), raw));
    };

    // A retry of a transaction the provider already holds is the same broadcast.
    const auto known = sendAgainst(-32000, "already known");
    ASSERT_TRUE(known.has_value()) << (known ? "" : known.error().message);
    EXPECT_EQ(*known, tx_hash);

    // Another transaction used the account nonce: the author prepares again.
    const auto stale = sendAgainst(-32000, "nonce too low: next nonce 8, tx nonce 7");
    ASSERT_FALSE(stale.has_value());
    EXPECT_EQ(stale.error().kind, Kind::CONFLICT);

    // Unless this very transaction used it and was already mined.
    node->receipt = makeTransformationAddedReceipt(
        tx_hash, publication.name, author->address(), publication.content_hash);
    const auto mined = sendAgainst(-32000, "nonce too low");
    ASSERT_TRUE(mined.has_value()) << (mined ? "" : mined.error().message);
    EXPECT_EQ(*mined, tx_hash);
    node->receipt = json{};

    EXPECT_EQ(sendAgainst(-32000, "replacement transaction underpriced").error().kind, Kind::CONFLICT);
    EXPECT_EQ(sendAgainst(-32000, "insufficient funds for gas * price + value").error().kind, Kind::INVALID);
    EXPECT_EQ(sendAgainst(-32000, "intrinsic gas too low").error().kind, Kind::INVALID);
    EXPECT_EQ(sendAgainst(-32603, "internal error").error().kind, Kind::UPSTREAM);
    EXPECT_TRUE(node->sent_raw_transactions.empty());
}

// ---------------------------------------------------------------------------
// Contract deployment and upgrade
// ---------------------------------------------------------------------------

namespace
{
    // A node serving the makeManifest() deployment, owned by `owner`, that a manifest
    // from operatorManifest() verifies against.
    std::shared_ptr<FakeNode> makeDeployedNode(const publish::Signer & owner)
    {
        auto node = std::make_shared<FakeNode>();
        node->mine_deployments = true;
        node->implementation_by_proxy[REGISTRY_ADDRESS] = wordOfAddress(REGISTRY_IMPL_ADDRESS);
        node->implementation_by_proxy[RUNNER_ADDRESS] = wordOfAddress(RUNNER_IMPL_ADDRESS);
        node->owner_word = wordOfAddress(chain::addressToHex(owner.address()));
        return node;
    }

    publish::DeploymentManifest operatorManifest(const FakeNode & node, const publish::Signer & owner)
    {
        publish::DeploymentManifest manifest = makeManifest();
        // The fake node reports the same code for every address, so pin the manifest hashes to it.
        const auto code_bytes = evmc::from_hex(node.code).value();
        const std::string code_hash =
            chain::bytes32ToHex(chain::keccakBytes(code_bytes.data(), code_bytes.size()));
        manifest.registry_impl_code_hash = code_hash;
        manifest.runner_impl_code_hash = code_hash;
        manifest.registry_tx = hexBytes(0x60, 32);
        manifest.runner_tx = hexBytes(0x61, 32);
        manifest.owner = chain::addressToHex(owner.address());
        return manifest;
    }

    std::string proxyOf(const publish::PtContract contract)
    {
        return contract == publish::PtContract::REGISTRY ? REGISTRY_ADDRESS : RUNNER_ADDRESS;
    }

    std::filesystem::path implementationOf(const DeployArtifacts & artifacts, const publish::PtContract contract)
    {
        return contract == publish::PtContract::REGISTRY ? artifacts.registry_impl_bin : artifacts.runner_impl_bin;
    }
}

TEST(PublishDeploy, DeploysARegistryThenARunnerWithSequentialNoncesAndVerifiesThem)
{
    asio::io_context io_context;
    const auto signer = makeSigner();
    const auto paths = makeTempEventsPaths("publish_deploy");
    const auto artifacts = writeDeployArtifacts(paths.root / "bin");

    auto node = std::make_shared<FakeNode>();
    node->mine_deployments = true;
    // A provider's pending transaction count advances with every accepted transaction.
    FakeNode & chain_state = *node;
    node->on_send = [&chain_state](const std::string &) { ++chain_state.tx_count; };
    // Deployment order: registry impl (0xa0), registry proxy (0xa1), runner impl (0xa2),
    // runner proxy (0xa3).
    node->implementation_by_proxy[hexAddress(0xA1)] = wordOfAddress(hexAddress(0xA0));
    node->implementation_by_proxy[hexAddress(0xA3)] = wordOfAddress(hexAddress(0xA2));
    node->owner_word = wordOfAddress(chain::addressToHex(signer->address()));

    const auto with_registry = runAwaitable(io_context, publish::deployContract(
        *makeClient(node), *signer, publish::PtContract::REGISTRY,
        artifacts.registry_impl_bin, artifacts.proxy_bin,
        publish::DeploymentManifest{.chain_id = CHAIN_ID}));
    ASSERT_TRUE(with_registry.has_value()) << (with_registry ? "" : with_registry.error());

    EXPECT_EQ(with_registry->registry_impl, hexAddress(0xA0));
    EXPECT_EQ(with_registry->registry, hexAddress(0xA1));
    EXPECT_EQ(with_registry->deployment_block, 52);   // the registry proxy's block
    EXPECT_EQ(with_registry->protocol_id, rpc::ptProtocolId());
    EXPECT_EQ(with_registry->protocol_version, rpc::PT_PROTOCOL_VERSION);
    EXPECT_EQ(with_registry->owner, chain::addressToHex(signer->address()));
    // A registry alone is a complete deployment; a runner is added separately.
    EXPECT_TRUE(with_registry->runner.empty());

    const auto deployed = runAwaitable(io_context, publish::deployContract(
        *makeClient(node), *signer, publish::PtContract::RUNNER,
        artifacts.runner_impl_bin, artifacts.proxy_bin, *with_registry));
    ASSERT_TRUE(deployed.has_value()) << (deployed ? "" : deployed.error());

    EXPECT_EQ(deployed->runner_impl, hexAddress(0xA2));
    EXPECT_EQ(deployed->runner, hexAddress(0xA3));
    EXPECT_EQ(deployed->registry, hexAddress(0xA1));
    EXPECT_EQ(deployed->deployment_block, 52);

    // One contract creation per contract, with consecutive nonces.
    ASSERT_EQ(node->sent_raw_transactions.size(), 4u);
    for(std::size_t i = 0; i < node->sent_raw_transactions.size(); ++i)
    {
        const auto fields = rawTransactionFields(node->sent_raw_transactions[i]);
        ASSERT_EQ(fields.size(), 12u);
        std::uint64_t nonce = 0;
        for(const std::uint8_t byte : fields[1]) nonce = (nonce << 8) | byte;
        EXPECT_EQ(nonce, 7u + i);
        EXPECT_TRUE(fields[5].empty());
    }

    // The runner proxy is created with its implementation as the only constructor
    // argument: it is bound to no registry.
    const auto creation = rawTransactionFields(node->sent_raw_transactions[3])[7];
    const auto implementation_word = encodeAddressWord(makeAddressFromByte(0xA2));
    ASSERT_GE(creation.size(), implementation_word.size());
    EXPECT_TRUE(std::equal(implementation_word.begin(), implementation_word.end(), creation.end() - 32));
}

TEST(PublishDeploy, WaitsForTheEndpointHeadToReachEachReceiptBlock)
{
    asio::io_context io_context;
    const auto signer = makeSigner();
    const auto paths = makeTempEventsPaths("publish_deploy_head");
    const auto artifacts = writeDeployArtifacts(paths.root / "bin");

    auto node = std::make_shared<FakeNode>();
    node->mine_deployments = true;
    node->implementation_by_proxy[hexAddress(0xA1)] = wordOfAddress(hexAddress(0xA0));
    node->owner_word = wordOfAddress(chain::addressToHex(signer->address()));
    // The endpoint's head starts behind the first receipt (block 51) and moves one block per
    // head lookup, as a lagging node catches up. No read after a send may see a head behind
    // the block that send was mined in, and every state read after it names that block, so
    // no node behind it can answer.
    node->head_block = 48;
    FakeNode & chain_state = *node;
    bool stale_read = false;
    std::vector<std::pair<std::string, json>> state_reads;
    node->transport_fault = [&chain_state, &stale_read, &state_reads](const json & request) -> std::optional<rpc::RpcError>
    {
        const std::string method = request.value("method", "");
        const auto mined = static_cast<std::int64_t>(50 + chain_state.sent_raw_transactions.size());
        if(method == "eth_blockNumber")
        {
            ++chain_state.head_block;
        }
        else if(!chain_state.sent_raw_transactions.empty() && method != "eth_getTransactionReceipt"
            && chain_state.head_block < mined)
        {
            stale_read = true;
        }
        const json & params = request.at("params");
        if(!chain_state.sent_raw_transactions.empty() && !params.empty()
           && (method == "eth_call" || method == "eth_getCode" || method == "eth_getStorageAt" || method == "eth_estimateGas"))
        {
            state_reads.emplace_back(chain::toHexQuantity(mined), params.size() > 1 ? params.back() : json());
        }
        return std::nullopt;
    };

    publish::DeployConfig config;
    config.receipt_poll_interval_ms = 1;
    const auto deployed = runAwaitable(io_context, publish::deployContract(
        *makeClient(node), *signer, publish::PtContract::REGISTRY,
        artifacts.registry_impl_bin, artifacts.proxy_bin,
        publish::DeploymentManifest{.chain_id = CHAIN_ID}, config));
    ASSERT_TRUE(deployed.has_value()) << (deployed ? "" : deployed.error());

    EXPECT_FALSE(stale_read);
    EXPECT_EQ(node->sent_raw_transactions.size(), 2u);
    EXPECT_GE(node->head_block, 52);
    // The proxy's gas estimate, then the verification reads.
    ASSERT_GE(state_reads.size(), 2u);
    for(const auto & [mined, block] : state_reads) EXPECT_EQ(block, mined);
}

TEST(PublishDeploy, FailsWithoutSendingMoreWhenTheEndpointHeadNeverReachesTheReceiptBlock)
{
    asio::io_context io_context;
    const auto signer = makeSigner();
    const auto paths = makeTempEventsPaths("publish_deploy_stuck_head");
    const auto artifacts = writeDeployArtifacts(paths.root / "bin");

    auto node = std::make_shared<FakeNode>();
    node->mine_deployments = true;
    node->head_block = 10;

    publish::DeployConfig config;
    config.receipt_poll_interval_ms = 1;
    config.receipt_deadline_ms = 50;
    const auto result = runAwaitable(io_context, publish::deployContract(
        *makeClient(node), *signer, publish::PtContract::REGISTRY,
        artifacts.registry_impl_bin, artifacts.proxy_bin,
        publish::DeploymentManifest{.chain_id = CHAIN_ID}, config));
    ASSERT_FALSE(result.has_value());
    EXPECT_NE(result.error().find("did not reach that block"), std::string::npos) << result.error();
    EXPECT_EQ(node->sent_raw_transactions.size(), 1u);
}

TEST(PublishDeploy, RefusesToSpendAboveTheConfiguredCeilings)
{
    asio::io_context io_context;
    const auto signer = makeSigner();
    const auto paths = makeTempEventsPaths("publish_deploy_ceiling");
    const auto artifacts = writeDeployArtifacts(paths.root / "bin");

    auto node = std::make_shared<FakeNode>();
    node->mine_deployments = true;
    node->gas_estimate = 5'000'000;

    const auto over_gas = runAwaitable(io_context, publish::deployContract(
        *makeClient(node), *signer, publish::PtContract::REGISTRY,
        artifacts.registry_impl_bin, artifacts.proxy_bin,
        publish::DeploymentManifest{.chain_id = CHAIN_ID},
        publish::DeployConfig{.max_gas = 1'000'000}));
    EXPECT_FALSE(over_gas.has_value());

    node->gas_estimate = 150'000;
    node->base_fee = 500'000'000'000;
    const auto over_fee = runAwaitable(io_context, publish::deployContract(
        *makeClient(node), *signer, publish::PtContract::REGISTRY,
        artifacts.registry_impl_bin, artifacts.proxy_bin,
        publish::DeploymentManifest{.chain_id = CHAIN_ID}));
    EXPECT_FALSE(over_fee.has_value());

    EXPECT_TRUE(node->sent_raw_transactions.empty());
}

TEST(PublishDeploy, DefaultGasCeilingAdmitsTheRegistryDeployUnderGlamsterdam)
{
    EXPECT_EQ(config::Config{}.publish.deployer_max_gas, publish::DeployConfig{}.max_gas);

    asio::io_context io_context;
    const auto signer = makeSigner();
    const auto paths = makeTempEventsPaths("publish_deploy_default_ceiling");
    const auto artifacts = writeDeployArtifacts(paths.root / "bin");

    auto node = std::make_shared<FakeNode>();
    node->mine_deployments = true;
    node->implementation_by_proxy[hexAddress(0xA1)] = wordOfAddress(hexAddress(0xA0));
    node->owner_word = wordOfAddress(chain::addressToHex(signer->address()));
    // What the registry implementation deploy used on Sepolia.
    node->gas_estimate = 20'500'000;

    const auto result = runAwaitable(io_context, publish::deployContract(
        *makeClient(node), *signer, publish::PtContract::REGISTRY,
        artifacts.registry_impl_bin, artifacts.proxy_bin,
        publish::DeploymentManifest{.chain_id = CHAIN_ID}));
    ASSERT_TRUE(result.has_value()) << result.error();
    EXPECT_FALSE(node->sent_raw_transactions.empty());
}

TEST(PublishDeploy, ReplacesEitherContractAndKeepsTheOther)
{
    for(const auto contract : {publish::PtContract::REGISTRY, publish::PtContract::RUNNER})
    {
        SCOPED_TRACE(publish::contractLabel(contract));
        asio::io_context io_context;
        const auto signer = makeSigner();
        const auto paths = makeTempEventsPaths(std::format("publish_replace_{}", publish::contractLabel(contract)));
        const auto artifacts = writeDeployArtifacts(paths.root / "bin");

        auto node = makeDeployedNode(*signer);
        const publish::DeploymentManifest manifest = operatorManifest(*node, *signer);
        // Deployment order: implementation (0xa0), proxy (0xa1).
        node->implementation_by_proxy[hexAddress(0xA1)] = wordOfAddress(hexAddress(0xA0));
        // The contract being replaced may have drifted; only the one that stays must verify.
        node->implementation_by_proxy[proxyOf(contract)] = wordOfAddress(hexAddress(0x01));

        const auto updated = runAwaitable(io_context, publish::deployContract(
            *makeClient(node), *signer, contract,
            implementationOf(artifacts, contract), artifacts.proxy_bin, manifest));
        ASSERT_TRUE(updated.has_value()) << (updated ? "" : updated.error());
        ASSERT_EQ(node->sent_raw_transactions.size(), 2u);
        const std::string proxy_tx = chain::normalizeHex(publish::transactionHash(node->sent_raw_transactions[1]));
        EXPECT_EQ(updated->owner, manifest.owner);

        if(contract == publish::PtContract::REGISTRY)
        {
            EXPECT_EQ(updated->registry, hexAddress(0xA1));
            EXPECT_EQ(updated->registry_impl, hexAddress(0xA0));
            EXPECT_EQ(updated->registry_tx, proxy_tx);
            EXPECT_EQ(updated->deployment_block, 52);
            EXPECT_EQ(updated->runner, manifest.runner);
            EXPECT_EQ(updated->runner_impl, manifest.runner_impl);
            EXPECT_EQ(updated->runner_impl_code_hash, manifest.runner_impl_code_hash);
            EXPECT_EQ(updated->runner_tx, manifest.runner_tx);
        }
        else
        {
            EXPECT_EQ(updated->runner, hexAddress(0xA1));
            EXPECT_EQ(updated->runner_impl, hexAddress(0xA0));
            EXPECT_EQ(updated->runner_tx, proxy_tx);
            EXPECT_EQ(updated->registry, manifest.registry);
            EXPECT_EQ(updated->registry_impl, manifest.registry_impl);
            EXPECT_EQ(updated->registry_impl_code_hash, manifest.registry_impl_code_hash);
            EXPECT_EQ(updated->registry_tx, manifest.registry_tx);
            EXPECT_EQ(updated->deployment_block, manifest.deployment_block);
        }
    }
}

TEST(PublishDeploy, AddsARunnerOnlyToADeploymentWithARegistry)
{
    asio::io_context io_context;
    const auto signer = makeSigner();
    const auto paths = makeTempEventsPaths("publish_deploy_runner_needs_registry");
    const auto artifacts = writeDeployArtifacts(paths.root / "bin");

    auto node = makeDeployedNode(*signer);
    const auto refused = runAwaitable(io_context, publish::deployContract(
        *makeClient(node), *signer, publish::PtContract::RUNNER,
        artifacts.runner_impl_bin, artifacts.proxy_bin,
        publish::DeploymentManifest{.chain_id = CHAIN_ID}));
    EXPECT_FALSE(refused.has_value());
    EXPECT_TRUE(node->sent_raw_transactions.empty());

    // A registry-only manifest gains a runner.
    node->implementation_by_proxy[hexAddress(0xA1)] = wordOfAddress(hexAddress(0xA0));
    const auto added = runAwaitable(io_context, publish::deployContract(
        *makeClient(node), *signer, publish::PtContract::RUNNER,
        artifacts.runner_impl_bin, artifacts.proxy_bin, withoutRunner(operatorManifest(*node, *signer))));
    ASSERT_TRUE(added.has_value()) << (added ? "" : added.error());
    EXPECT_EQ(added->runner, hexAddress(0xA1));
}

TEST(PublishDeploy, RefusesAnotherAccountsDeploymentWithoutSpendingGas)
{
    asio::io_context io_context;
    const auto signer = makeSigner();
    const auto paths = makeTempEventsPaths("publish_deploy_foreign");
    const auto artifacts = writeDeployArtifacts(paths.root / "bin");

    auto node = makeDeployedNode(*signer);
    publish::DeploymentManifest foreign = operatorManifest(*node, *signer);
    foreign.owner = hexAddress(0x77);

    for(const auto contract : {publish::PtContract::REGISTRY, publish::PtContract::RUNNER})
    {
        SCOPED_TRACE(publish::contractLabel(contract));
        EXPECT_FALSE(runAwaitable(io_context, publish::deployContract(
            *makeClient(node), *signer, contract,
            implementationOf(artifacts, contract), artifacts.proxy_bin, foreign)).has_value());
    }
    EXPECT_TRUE(node->sent_raw_transactions.empty());
}

TEST(PublishDeploy, RefusesToDeployARunnerNextToAnUnverifiedRegistryWithoutSpendingGas)
{
    asio::io_context io_context;
    const auto signer = makeSigner();
    const auto paths = makeTempEventsPaths("publish_runner_registry_preflight");
    const auto artifacts = writeDeployArtifacts(paths.root / "bin");

    for(const std::string drift : {"chain", "protocol", "implementation", "code", "owner", "missing"})
    {
        SCOPED_TRACE(drift);
        auto node = makeDeployedNode(*signer);
        const auto manifest = operatorManifest(*node, *signer);
        if(drift == "chain") ++node->chain_id;
        if(drift == "implementation") node->implementation_by_proxy[REGISTRY_ADDRESS] = wordOfAddress(hexAddress(0x01));
        if(drift == "code") node->code = "0x6001";
        if(drift == "owner") node->owner_word = wordOfAddress(hexAddress(0x02));
        if(drift == "missing") node->code = "0x";
        if(drift == "protocol")
        {
            node->call_override = [](const json & request)
            {
                return rpcResult(request, wordOfFill(0x00));
            };
        }

        const auto deployed = runAwaitable(io_context, publish::deployContract(
            *makeClient(node), *signer, publish::PtContract::RUNNER,
            artifacts.runner_impl_bin, artifacts.proxy_bin, manifest));
        EXPECT_FALSE(deployed.has_value());
        EXPECT_TRUE(node->sent_raw_transactions.empty());
    }
}

TEST(PublishDeploy, RefusesToDeployARegistryNextToAnUnverifiedRunnerWithoutSpendingGas)
{
    asio::io_context io_context;
    const auto signer = makeSigner();
    const auto paths = makeTempEventsPaths("publish_registry_runner_preflight");
    const auto artifacts = writeDeployArtifacts(paths.root / "bin");

    for(const std::string drift : {"protocol", "implementation", "owner"})
    {
        SCOPED_TRACE(drift);
        auto node = makeDeployedNode(*signer);
        const auto manifest = operatorManifest(*node, *signer);
        if(drift == "implementation") node->implementation_by_proxy[RUNNER_ADDRESS] = wordOfAddress(hexAddress(0x01));
        if(drift == "owner") node->owner_word = wordOfAddress(hexAddress(0x02));
        if(drift == "protocol")
        {
            node->call_override = [](const json & request)
            {
                return rpcResult(request, wordOfFill(0x00));
            };
        }

        const auto deployed = runAwaitable(io_context, publish::deployContract(
            *makeClient(node), *signer, publish::PtContract::REGISTRY,
            artifacts.registry_impl_bin, artifacts.proxy_bin, manifest));
        EXPECT_FALSE(deployed.has_value());
        EXPECT_TRUE(node->sent_raw_transactions.empty());
    }
}

TEST(PublishUpgrade, RefusesAProtocolVersionChangeWithoutSpendingGas)
{
    asio::io_context io_context;
    const auto signer=makeSigner();
    auto node=makeDeployedNode(*signer);
    auto manifest=operatorManifest(*node,*signer);
    manifest.protocol_version=rpc::PT_PROTOCOL_VERSION-1;
    const auto upgraded=runAwaitable(io_context,publish::upgradeContract(
        *makeClient(node),*signer,publish::PtContract::REGISTRY,{},manifest));
    ASSERT_FALSE(upgraded);
    EXPECT_NE(upgraded.error().find("fresh deployment"),std::string::npos);
    EXPECT_TRUE(node->sent_raw_transactions.empty());
}

TEST(PublishUpgrade, UpgradesEitherProxyInPlace)
{
    for(const auto contract : {publish::PtContract::REGISTRY, publish::PtContract::RUNNER})
    {
        SCOPED_TRACE(publish::contractLabel(contract));
        asio::io_context io_context;
        const auto signer = makeSigner();
        const auto paths = makeTempEventsPaths(std::format("publish_upgrade_{}", publish::contractLabel(contract)));
        const auto artifacts = writeDeployArtifacts(paths.root / "bin");

        auto node = makeDeployedNode(*signer);
        const publish::DeploymentManifest manifest = operatorManifest(*node, *signer);
        const std::string proxy = proxyOf(contract);
        // The implementation deploys at 0xa0; the upgrade call that follows repoints the proxy.
        FakeNode & chain_state = *node;
        node->on_send = [&chain_state, proxy](const std::string &)
        {
            if(chain_state.sent_raw_transactions.size() == 2)
            {
                chain_state.implementation_by_proxy[proxy] = wordOfAddress(hexAddress(0xA0));
            }
        };

        const auto updated = runAwaitable(io_context, publish::upgradeContract(
            *makeClient(node), *signer, contract, implementationOf(artifacts, contract), manifest));
        ASSERT_TRUE(updated.has_value()) << (updated ? "" : updated.error());

        EXPECT_EQ(updated->registry, manifest.registry);
        EXPECT_EQ(updated->runner, manifest.runner);
        EXPECT_EQ(updated->registry_tx, manifest.registry_tx);
        EXPECT_EQ(updated->runner_tx, manifest.runner_tx);
        EXPECT_EQ(updated->deployment_block, manifest.deployment_block);
        if(contract == publish::PtContract::REGISTRY)
        {
            EXPECT_EQ(updated->registry_impl, hexAddress(0xA0));
            EXPECT_EQ(updated->runner_impl, manifest.runner_impl);
        }
        else
        {
            EXPECT_EQ(updated->runner_impl, hexAddress(0xA0));
            EXPECT_EQ(updated->registry_impl, manifest.registry_impl);
        }

        // The second transaction is the owner's upgradeToAndCall(newImpl, "") on the proxy.
        ASSERT_EQ(node->sent_raw_transactions.size(), 2u);
        const auto upgrade = publish::decodeSignedTransaction(node->sent_raw_transactions[1]);
        ASSERT_TRUE(upgrade.has_value()) << (upgrade ? "" : upgrade.error());
        EXPECT_EQ(upgrade->sender, signer->address());
        ASSERT_TRUE(upgrade->transaction.to.has_value());
        EXPECT_EQ(chain::addressToHex(*upgrade->transaction.to), proxy);

        const auto & data = upgrade->transaction.data;
        const auto selector = chain::constructSelector("upgradeToAndCall(address,bytes)");
        ASSERT_GE(data.size(), 4u + 32u);
        EXPECT_TRUE(std::equal(selector.begin(), selector.end(), data.begin()));
        const auto implementation_word = encodeAddressWord(makeAddressFromByte(0xA0));
        EXPECT_TRUE(std::equal(implementation_word.begin(), implementation_word.end(), data.begin() + 4));
    }
}

TEST(PublishUpgrade, RefusesWhenTheDeploymentIsNotTheSignersOrHasDrifted)
{
    asio::io_context io_context;
    const auto signer = makeSigner();
    const auto paths = makeTempEventsPaths("publish_upgrade_refusals");
    const auto artifacts = writeDeployArtifacts(paths.root / "bin");

    auto node = makeDeployedNode(*signer);
    const publish::DeploymentManifest manifest = operatorManifest(*node, *signer);

    // Another account's deployment: nothing is sent.
    publish::DeploymentManifest foreign = manifest;
    foreign.owner = hexAddress(0x77);
    for(const auto contract : {publish::PtContract::REGISTRY, publish::PtContract::RUNNER})
    {
        SCOPED_TRACE(publish::contractLabel(contract));
        EXPECT_FALSE(runAwaitable(io_context, publish::upgradeContract(
            *makeClient(node), *signer, contract, implementationOf(artifacts, contract), foreign)).has_value());
    }

    // A manifest without a runner has none to upgrade.
    EXPECT_FALSE(runAwaitable(io_context, publish::upgradeContract(
        *makeClient(node), *signer, publish::PtContract::RUNNER, artifacts.runner_impl_bin,
        withoutRunner(manifest))).has_value());
    EXPECT_TRUE(node->sent_raw_transactions.empty());

    // A proxy that no longer matches the manifest is not upgraded, nor is the other one.
    node->implementation_by_proxy[RUNNER_ADDRESS] = wordOfAddress(hexAddress(0x01));
    for(const auto contract : {publish::PtContract::REGISTRY, publish::PtContract::RUNNER})
    {
        SCOPED_TRACE(publish::contractLabel(contract));
        EXPECT_FALSE(runAwaitable(io_context, publish::upgradeContract(
            *makeClient(node), *signer, contract, implementationOf(artifacts, contract), manifest)).has_value());
    }
    EXPECT_TRUE(node->sent_raw_transactions.empty());

    // An upgrade the proxy did not take fails verification instead of producing a manifest.
    node->implementation_by_proxy[RUNNER_ADDRESS] = wordOfAddress(RUNNER_IMPL_ADDRESS);
    EXPECT_FALSE(runAwaitable(io_context, publish::upgradeContract(
        *makeClient(node), *signer, publish::PtContract::RUNNER, artifacts.runner_impl_bin, manifest)).has_value());
    EXPECT_EQ(node->sent_raw_transactions.size(), 2u);
}

TEST(PublishUpgrade, RefusesToUpgradeUntilTheNewImplementationCodeCanBeRead)
{
    asio::io_context io_context;
    const auto signer = makeSigner();
    const auto paths = makeTempEventsPaths("publish_upgrade_code_preflight");
    const auto artifacts = writeDeployArtifacts(paths.root / "bin");
    auto node = makeDeployedNode(*signer);
    const auto manifest = operatorManifest(*node, *signer);
    node->on_send = [&node](const std::string &) { node->code_by_address[hexAddress(0xA0)] = "0x"; };

    const auto upgraded = runAwaitable(io_context, publish::upgradeContract(
        *makeClient(node), *signer, publish::PtContract::RUNNER, artifacts.runner_impl_bin, manifest));
    EXPECT_FALSE(upgraded.has_value());
    EXPECT_EQ(node->sent_raw_transactions.size(), 1u);
    EXPECT_EQ(node->implementation_by_proxy.at(RUNNER_ADDRESS), wordOfAddress(RUNNER_IMPL_ADDRESS));
}

TEST(PublishUpgrade, RefusesAnImplementationThatIsNotThisPtProtocolBeforeUpgrading)
{
    asio::io_context io_context;
    const auto signer = makeSigner();
    const auto paths = makeTempEventsPaths("publish_upgrade_identity_preflight");
    const auto artifacts = writeDeployArtifacts(paths.root / "bin");

    for(const auto contract : {publish::PtContract::REGISTRY, publish::PtContract::RUNNER})
    {
        SCOPED_TRACE(publish::contractLabel(contract));
        auto node = makeDeployedNode(*signer);
        const auto manifest = operatorManifest(*node, *signer);

        // The newly deployed implementation answers another protocol version.
        node->call_override = [](const json & request) -> std::string
        {
            const json & call = request.at("params").at(0);
            if(chain::normalizeHex(call.value("to", "")) == hexAddress(0xA0)
               && call.value("data", "").starts_with(selectorOf("protocolVersion()")))
            {
                return rpcResult(request, wordOfUint(rpc::PT_PROTOCOL_VERSION + 1));
            }
            return {};
        };

        const auto upgraded = runAwaitable(io_context, publish::upgradeContract(
            *makeClient(node), *signer, contract, implementationOf(artifacts, contract), manifest));
        ASSERT_FALSE(upgraded.has_value());
        EXPECT_NE(upgraded.error().find("the proxy was not upgraded"), std::string::npos);
        // Only the implementation was deployed; no upgradeToAndCall was sent.
        EXPECT_EQ(node->sent_raw_transactions.size(), 1u);
        EXPECT_EQ(node->implementation_by_proxy.at(proxyOf(contract)),
            wordOfAddress(contract == publish::PtContract::REGISTRY ? REGISTRY_IMPL_ADDRESS : RUNNER_IMPL_ADDRESS));
    }
}

TEST(PublishUpgrade, FailedPostUpgradeVerificationIncludesManifestRecoveryValues)
{
    for(const auto contract : {publish::PtContract::REGISTRY, publish::PtContract::RUNNER})
    {
        const std::string label(publish::contractLabel(contract));
        SCOPED_TRACE(label);
        asio::io_context io_context;
        const auto signer = makeSigner();
        const auto paths = makeTempEventsPaths(std::format("publish_upgrade_recovery_{}", label));
        const auto artifacts = writeDeployArtifacts(paths.root / "bin");
        auto node = makeDeployedNode(*signer);
        const auto manifest = operatorManifest(*node, *signer);
        const std::string proxy = proxyOf(contract);
        const std::vector<std::uint8_t> new_code{0x60, 0x01};
        const std::string new_code_hash = chain::bytes32ToHex(chain::keccakBytes(new_code));
        node->code_by_address[hexAddress(0xA0)] = chain::bytesToHex(new_code);
        node->on_send = [&node, proxy](const std::string &)
        {
            if(node->sent_raw_transactions.size() == 2)
            {
                node->implementation_by_proxy[proxy] = wordOfAddress(hexAddress(0xA0));
                node->call_override = [](const json & request)
                {
                    return rpcError(request, -32005, "rate limit exceeded");
                };
            }
        };

        const auto upgraded = runAwaitable(io_context, publish::upgradeContract(
            *makeClient(node), *signer, contract, implementationOf(artifacts, contract), manifest));
        ASSERT_FALSE(upgraded.has_value());
        ASSERT_EQ(node->sent_raw_transactions.size(), 2u);
        EXPECT_NE(upgraded.error().find(publish::transactionHash(node->sent_raw_transactions.back())), std::string::npos);
        EXPECT_NE(upgraded.error().find(label + "_impl=" + hexAddress(0xA0)), std::string::npos);
        EXPECT_NE(upgraded.error().find(label + "_impl_code_hash=" + new_code_hash), std::string::npos);

        // The reported values restore a manifest that verifies after the provider recovers.
        node->call_override = {};
        auto recovered = manifest;
        if(contract == publish::PtContract::REGISTRY)
        {
            recovered.registry_impl = hexAddress(0xA0);
            recovered.registry_impl_code_hash = new_code_hash;
        }
        else
        {
            recovered.runner_impl = hexAddress(0xA0);
            recovered.runner_impl_code_hash = new_code_hash;
        }
        EXPECT_TRUE(runAwaitable(io_context, publish::verifyDeployment(*makeClient(node), recovered)).has_value());
    }
}

TEST(PtReads, VerifiesEveryPinnedDependencyAndImplementationAtOneBlock)
{
    asio::io_context io;
    auto node = std::make_shared<FakeNode>();
    const auto client = makeClient(node);
    const auto local_impl = makeAddressFromByte(0x10);
    const auto remote_impl = makeAddressFromByte(0x20);
    const auto local_leaf = makeAddressFromByte(0x11);
    const auto remote_leaf = makeAddressFromByte(0x21);
    const auto local_root = makeAddressFromByte(0x12);
    const auto remote_root = makeAddressFromByte(0x22);
    const auto local_child = makeAddressFromByte(0x13);
    const auto remote_child = makeAddressFromByte(0x23);
    const auto cloneCode = [](const chain::Address & implementation, const chain::Address & leaf, pt::EntityKind kind)
    {
        // Header: one dimension, a one-byte name and depth 0; dimensionAt[0], the name, then one
        // dependency.
        std::vector<std::uint8_t> args(pt::CLONE_HEADER + 2 + 1 + 1 + 21, 0);
        args[62] = 1;
        args[63] = 1;
        args[pt::CLONE_HEADER + 2] = 'C';
        args[pt::CLONE_HEADER + 3] = 1;
        args[pt::CLONE_HEADER + 4] = static_cast<std::uint8_t>(kind);
        std::copy_n(leaf.bytes, 20, args.begin() + pt::CLONE_HEADER + 5);
        const auto creation = pt::connectorCloneCode(implementation, args);
        return std::vector<std::uint8_t>(creation.begin() + 10, creation.end());
    };
    for(const auto kind : {pt::EntityKind::TRANSFORMATION, pt::EntityKind::CONDITION})
    {
        const std::map<chain::Address, std::vector<std::uint8_t>> expected{
            {local_impl, {0x60, 0x01}}, {local_leaf, {0x60, 0x02}},
            {local_child, cloneCode(local_impl, local_leaf, kind)},
            {local_root, cloneCode(local_impl, local_child, pt::EntityKind::CONNECTOR)}};
        node->code_by_address[chain::addressToHex(remote_impl)] = "0x6001";
        node->code_by_address[chain::addressToHex(remote_leaf)] = "0x6002";
        node->code_by_address[chain::addressToHex(remote_child)] = chain::bytesToHex(cloneCode(remote_impl, remote_leaf, kind));
        node->code_by_address[chain::addressToHex(remote_root)] = chain::bytesToHex(cloneCode(remote_impl, remote_child, pt::EntityKind::CONNECTOR));
        const std::string block = hexBytes(0x73, 32);
        const auto verify = [&]
        {
            std::map<chain::Address, std::vector<std::uint8_t>> fetched_code;
            return runAwaitable(io, rpc::verifyEntityCode(*client,
                pt::EntityKind::CONNECTOR, remote_root, local_root, expected, block, fetched_code));
        };
        const auto valid = verify();
        ASSERT_TRUE(valid);
        EXPECT_TRUE(*valid);
        node->code_by_address[chain::addressToHex(remote_leaf)] = "0x6003";
        const auto spoofed = verify();
        ASSERT_TRUE(spoofed);
        EXPECT_FALSE(*spoofed);
        node->code_by_address[chain::addressToHex(remote_leaf)] = "0x6002";
        node->code_by_address[chain::addressToHex(remote_impl)] = "0x6003";
        const auto wrong_impl = verify();
        ASSERT_TRUE(wrong_impl);
        EXPECT_FALSE(*wrong_impl);
        for(const auto & params : node->code_requests) EXPECT_EQ(params[1]["blockHash"], block);
        node->code_requests.clear();
    }

    const auto local_sibling = makeAddressFromByte(0x14);
    const auto remote_sibling = makeAddressFromByte(0x24);
    const std::map<chain::Address, std::vector<std::uint8_t>> shared{
        {local_impl, {0x60, 0x01}}, {local_leaf, {0x60, 0x02}},
        {local_child, cloneCode(local_impl, local_leaf, pt::EntityKind::TRANSFORMATION)},
        {local_root, cloneCode(local_impl, local_child, pt::EntityKind::CONNECTOR)},
        {local_sibling, cloneCode(local_impl, local_child, pt::EntityKind::CONNECTOR)}};
    node->code_by_address[chain::addressToHex(remote_impl)] = "0x6001";
    node->code_by_address[chain::addressToHex(remote_child)] =
        chain::bytesToHex(cloneCode(remote_impl, remote_leaf, pt::EntityKind::TRANSFORMATION));
    node->code_by_address[chain::addressToHex(remote_sibling)] =
        chain::bytesToHex(cloneCode(remote_impl, remote_child, pt::EntityKind::CONNECTOR));
    const auto verify_roots = [&]
    {
        std::map<chain::Address, std::vector<std::uint8_t>> fetched_code;
        for(const auto & [remote, local] : {std::pair{remote_root, local_root}, std::pair{remote_sibling, local_sibling}})
        {
            const auto verified = runAwaitable(io, rpc::verifyEntityCode(*client, pt::EntityKind::CONNECTOR,
                remote, local, shared, hexBytes(0x73, 32), fetched_code));
            ASSERT_TRUE(verified);
            EXPECT_TRUE(*verified);
        }
    };
    verify_roots();
    EXPECT_EQ(node->code_requests.size(), 5u);
    std::set<std::string> fetched;
    for(const auto & params : node->code_requests) EXPECT_TRUE(fetched.insert(params[0].get<std::string>()).second);
    node->code_requests.clear();
    node->code_by_address[chain::addressToHex(remote_leaf)] = "0x6003";
    std::map<chain::Address, std::vector<std::uint8_t>> next_request;
    const auto changed = runAwaitable(io, rpc::verifyEntityCode(*client, pt::EntityKind::CONNECTOR,
        remote_root, local_root, shared, hexBytes(0x74, 32), next_request));
    ASSERT_TRUE(changed);
    EXPECT_FALSE(*changed);

    EXPECT_FALSE(pt::decodeConnectorClone(std::vector<std::uint8_t>{0x60, 0x00}));
    auto malformed = cloneCode(local_impl, local_leaf, pt::EntityKind::TRANSFORMATION);
    malformed[0] = 0;
    EXPECT_FALSE(pt::decodeConnectorClone(malformed));
    malformed = cloneCode(local_impl, local_leaf, pt::EntityKind::TRANSFORMATION);
    malformed.pop_back();
    EXPECT_FALSE(pt::decodeConnectorClone(malformed));
}
