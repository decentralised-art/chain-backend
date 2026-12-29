#include "unit-tests.hpp"

#include <algorithm>
#include <filesystem>

#include "artifact.hpp"
#include "chain.hpp"

using namespace dcn;

namespace
{
    pt::ArtifactBundle makeBundle()
    {
        return pt::ArtifactBundle{
            .kind = pt::EntityKind::TRANSFORMATION,
            .name = "Scale",
            .definition = {
                {"author", "0x1111111111111111111111111111111111111111"},
                {"transformation", {{"argsCount", 1}, {"name", "Scale"}, {"solSrc", "return x * args[0];"}}}},
            .sol_src = "return x * args[0];",
            .generated_solidity = "contract Scale {}",
            .pt_revision = chain::bytes32ToHex(chain::keccakString("PT sources")),
            .solc_version = "0.8.30",
            .imports = {"TransformationBase.sol"}};
    }
}

// The content hash a publication carries is the keccak256 of the bundle's canonical bytes,
// so the same bundle always yields the same hash and any change yields another.
TEST(ArtifactBundle, CanonicalBytesGiveAStableContentHash)
{
    const auto first = pt::encodeArtifactBundle(makeBundle());
    const auto second = pt::encodeArtifactBundle(makeBundle());
    ASSERT_TRUE(first);
    ASSERT_TRUE(second);
    EXPECT_EQ(*first, *second);
    EXPECT_EQ(pt::artifactContentHash(*first), chain::bytes32ToHex(pt::computeContentHash(*first)));

    auto changed = makeBundle();
    changed.sol_src = "return x * args[0] + 1;";
    const auto other = pt::encodeArtifactBundle(changed);
    ASSERT_TRUE(other);
    EXPECT_NE(pt::artifactContentHash(*other), pt::artifactContentHash(*first));
}

TEST(ArtifactBundle, DecodesOnlyBoundedCanonicalBytes)
{
    const auto encoded = pt::encodeArtifactBundle(makeBundle());
    ASSERT_TRUE(encoded);
    const auto decoded = pt::decodeArtifactBundle(*encoded);
    ASSERT_TRUE(decoded);
    EXPECT_EQ(decoded->name, "Scale");
    EXPECT_FALSE(pt::decodeArtifactBundle(*encoded + "\n"));
    EXPECT_FALSE(pt::decodeArtifactBundle("{}"));
    EXPECT_FALSE(pt::decodeArtifactBundle(std::string(pt::MAX_ARTIFACT_BYTES+1,' ')));
}

TEST(ArtifactBundle, ImportedSourceChangesChangePublicationIdentity)
{
    const std::string own_unit = "Scale.sol";
    std::map<std::string, std::string> sources{
        {own_unit, chain::bytes32ToHex(chain::keccakString("generated source"))},
        {"transformation/TransformationBase.sol", chain::bytes32ToHex(chain::keccakString("base implementation"))},
        {"entity/PTEntity.sol", chain::bytes32ToHex(chain::keccakString("entity identity"))}};
    auto bundle = makeBundle();
    bundle.pt_revision = pt::artifactSourcesRevision(sources, own_unit);
    const auto first = pt::encodeArtifactBundle(bundle);
    ASSERT_TRUE(first);
    sources[own_unit] = chain::bytes32ToHex(chain::keccakString("other source unit path"));
    EXPECT_EQ(pt::artifactSourcesRevision(sources, own_unit), bundle.pt_revision);
    for(const auto & unit : {"transformation/TransformationBase.sol", "entity/PTEntity.sol"})
    {
        sources[unit] = chain::bytes32ToHex(chain::keccakString(std::string(unit) + " updated"));
        bundle.pt_revision = pt::artifactSourcesRevision(sources, own_unit);
        const auto changed = pt::encodeArtifactBundle(bundle);
        ASSERT_TRUE(changed);
        EXPECT_NE(pt::artifactContentHash(*first), pt::artifactContentHash(*changed));
    }
    auto missing_revision = nlohmann::json::parse(*first);
    missing_revision["compiler"].erase("pt_revision");
    EXPECT_FALSE(pt::decodeArtifactBundle(missing_revision.dump()));
    bundle.pt_revision = "invalid";
    EXPECT_FALSE(pt::encodeArtifactBundle(bundle));
}

TEST(ArtifactBundle, RuntimeCodeForAContentHashIsImmutable)
{
    registry::SQLiteRegistryStore store(":memory:");
    const auto hash = chain::bytes32ToHex(chain::keccakString("artifact"));
    const std::vector<std::uint8_t> code{0x60, 0x01};
    ASSERT_TRUE(store.putRuntimeCode(hash, code));
    EXPECT_TRUE(store.putRuntimeCode(hash, code));
    EXPECT_FALSE(store.putRuntimeCode(hash, {0x60, 0x02}));
    EXPECT_FALSE(store.putRuntimeCode(hash, {}));
    EXPECT_EQ(store.getRuntimeCode(hash), code);
}

TEST(ArtifactBundle, StoreChecksHashAndRetainsBytesAcrossReopen)
{
    const auto encoded = pt::encodeArtifactBundle(makeBundle());
    ASSERT_TRUE(encoded);
    const auto hash = pt::artifactContentHash(*encoded);
    const auto path = std::filesystem::path(DECENTRALISED_ART_TEST_BINARY_DIR) / "tests" / "artifact-retention.sqlite";
    std::filesystem::remove(path);
    {
        registry::SQLiteRegistryStore store(path.string());
        EXPECT_FALSE(store.putArtifact(chain::bytes32ToHex(evmc::bytes32{}),*encoded));
        EXPECT_FALSE(store.putArtifact(pt::artifactContentHash("{}"),"{}"));
        ASSERT_TRUE(store.putArtifact(hash,*encoded));
        EXPECT_TRUE(store.putArtifact(hash,*encoded));
    }
    registry::SQLiteRegistryStore reopened(path.string());
    EXPECT_EQ(reopened.getArtifact(hash),std::optional(*encoded));
}

TEST(ArtifactBundle, CanonicalizesImportAndDependencyOrder)
{
    auto first_bundle = makeBundle();
    first_bundle.imports = {"z.sol", "a.sol", "a.sol"};
    first_bundle.dependencies = {
        {.kind = pt::EntityKind::TRANSFORMATION, .name = "Z", .content_hash = chain::bytes32ToHex(chain::keccakString("z"))},
        {.kind = pt::EntityKind::CONDITION, .name = "A", .content_hash = chain::bytes32ToHex(chain::keccakString("a"))}};
    auto second_bundle = first_bundle;
    std::ranges::reverse(second_bundle.dependencies);

    const auto first = pt::encodeArtifactBundle(first_bundle);
    const auto second = pt::encodeArtifactBundle(second_bundle);
    ASSERT_TRUE(first);
    ASSERT_TRUE(second);
    EXPECT_EQ(*first, *second);
}

// Whether solc appended its CBOR metadata trailer changes the bytecode, so the bundle records it
// with the other compiler settings, and a bundle without it is refused.
TEST(ArtifactBundle, RecordsWhetherTheBytecodeCarriesCborMetadata)
{
    const auto encoded = pt::encodeArtifactBundle(makeBundle());
    ASSERT_TRUE(encoded);
    EXPECT_NE(encoded->find("\"cbor_metadata\":false"), std::string::npos);
    const auto decoded = pt::decodeArtifactBundle(*encoded);
    ASSERT_TRUE(decoded);
    EXPECT_FALSE(decoded->cbor_metadata);

    auto with_trailer = makeBundle();
    with_trailer.cbor_metadata = true;
    const auto other = pt::encodeArtifactBundle(with_trailer);
    ASSERT_TRUE(other);
    EXPECT_NE(pt::artifactContentHash(*other), pt::artifactContentHash(*encoded));
    const auto decoded_other = pt::decodeArtifactBundle(*other);
    ASSERT_TRUE(decoded_other);
    EXPECT_TRUE(decoded_other->cbor_metadata);

    auto value = nlohmann::json::parse(*encoded);
    value["compiler"].erase("cbor_metadata");
    EXPECT_FALSE(pt::decodeArtifactBundle(value.dump()));
}

// Only a complete bundle is hashed into a publication.
TEST(ArtifactBundle, RefusesAnIncompleteBundle)
{
    auto no_source = makeBundle();
    no_source.sol_src.clear();
    EXPECT_FALSE(pt::encodeArtifactBundle(no_source));
    auto no_generated = makeBundle();
    no_generated.generated_solidity.clear();
    EXPECT_FALSE(pt::encodeArtifactBundle(no_generated));

    auto bad_hash = makeBundle();
    bad_hash.dependencies = {{.kind = pt::EntityKind::CONDITION, .name = "A", .content_hash = "0x1234"}};
    EXPECT_FALSE(pt::encodeArtifactBundle(bad_hash));

    // A bundle holds exactly its own members.
    const auto encoded = pt::encodeArtifactBundle(makeBundle());
    ASSERT_TRUE(encoded);
    auto extra = nlohmann::json::parse(*encoded);
    extra["metadata_hash"] = chain::bytes32ToHex(chain::keccakString("metadata"));
    EXPECT_FALSE(pt::decodeArtifactBundle(extra.dump()));
}

// A connector is a clone of the shared ConnectorBase: its bundle carries no source of its own.
TEST(ArtifactBundle, ConnectorCarriesNoSource)
{
    auto connector = makeBundle();
    connector.kind = pt::EntityKind::CONNECTOR;
    connector.sol_src.clear();
    connector.generated_solidity.clear();
    connector.imports.clear();
    const auto encoded = pt::encodeArtifactBundle(connector);
    ASSERT_TRUE(encoded) << encoded.error();
    const auto decoded = pt::decodeArtifactBundle(*encoded);
    ASSERT_TRUE(decoded);
    EXPECT_TRUE(decoded->generated_solidity.empty());
    EXPECT_TRUE(decoded->imports.empty());

    auto with_fragment = connector;
    with_fragment.sol_src = "return x;";
    EXPECT_FALSE(pt::encodeArtifactBundle(with_fragment));
    auto with_generated = connector;
    with_generated.generated_solidity = "import \"connector/ConnectorBase.sol\";";
    EXPECT_FALSE(pt::encodeArtifactBundle(with_generated));
    auto with_imports = connector;
    with_imports.imports = {"connector/ConnectorBase.sol"};
    EXPECT_FALSE(pt::encodeArtifactBundle(with_imports));
}
