#include "unit-tests.hpp"
#include "test_connector_helpers.hpp"
#include "sqlite_registry_store.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace dcn;
using namespace dcn::tests;

namespace
{
    using dcn::tests::helpers::addDimension;
    using dcn::tests::helpers::addScalarConnector;
    using dcn::tests::helpers::makeAddressFromByte;
    using dcn::tests::helpers::makeConnectorRecord;
    using dcn::tests::helpers::runAwaitable;

    TransformationRecord makeTransformationRecord(const std::string & name, const std::string & author_hex)
    {
        TransformationRecord record;
        record.set_author(author_hex);
        record.mutable_transformation()->set_name(name);
        return record;
    }

    ConditionRecord makeConditionRecord(const std::string & name, const std::string & author_hex)
    {
        ConditionRecord record;
        record.set_author(author_hex);
        record.mutable_condition()->set_name(name);
        return record;
    }

    evmc::bytes32 pathHash(std::initializer_list<std::uint32_t> dim_ids)
    {
        auto it = dim_ids.begin();
        EXPECT_TRUE(it != dim_ids.end());
        if(it == dim_ids.end())
        {
            return {};
        }

        evmc::bytes32 out = chain::dimPathHash(*it);
        ++it;
        for(; it != dim_ids.end(); ++it)
        {
            out = chain::concatPathHash(out, chain::dimPathHash(*it));
        }

        return out;
    }

    evmc::bytes32 expectedFormatHash(std::initializer_list<std::pair<std::string_view, evmc::bytes32>> labels)
    {
        std::vector<chain::ScalarHashEntry> hash_entries;
        hash_entries.reserve(labels.size());
        for(const auto & [scalar_name, path_hash] : labels)
        {
            hash_entries.push_back(chain::ScalarHashEntry{
                .scalar_hash = chain::keccakString(scalar_name),
                .path_hash = path_hash
            });
        }

        return chain::computeFormatHash(hash_entries);
    }

    bool containsScalarLabel(
        const std::vector<registry::ScalarLabel> & labels,
        std::string_view scalar,
        const evmc::bytes32 & path_hash)
    {
        for(const registry::ScalarLabel & label : labels)
        {
            if(label.scalar == scalar && chain::equalBytes32(label.path_hash, path_hash))
            {
                return true;
            }
        }

        return false;
    }

    std::vector<std::string> scalarNamesFromLabels(const std::vector<registry::ScalarLabel> & labels)
    {
        std::vector<std::string> names;
        names.reserve(labels.size());
        for(const registry::ScalarLabel & label : labels)
        {
            names.push_back(label.scalar);
        }

        std::sort(names.begin(), names.end());
        return names;
    }

    std::vector<std::string> getAllFormatConnectors(
        asio::io_context & io_context,
        registry::Registry & registry,
        const evmc::bytes32 & format_hash)
    {
        std::vector<std::string> connectors;
        std::optional<registry::NameCursor> after;
        while(true)
        {
            const auto page = runAwaitable(
                io_context,
                registry.getFormatConnectorNamesCursor(format_hash, after, 1024));
            connectors.insert(connectors.end(), page.entries.begin(), page.entries.end());

            if(!page.has_more)
            {
                EXPECT_FALSE(page.next_after.has_value());
                break;
            }

            if(!page.next_after.has_value())
            {
                ADD_FAILURE() << "Expected next_after cursor when has_more is true";
                return connectors;
            }
            after = page.next_after;
        }

        return connectors;
    }

    bool containsName(
        const std::vector<std::string> & names,
        const std::string & name)
    {
        return std::find(names.begin(), names.end(), name) != names.end();
    }
}

TEST_F(UnitTest, Registry_FormatHash_IsOrderIndependentAcrossDimensionOrder)
{
    asio::io_context io_context;
    registry::Registry registry(io_context);

    const std::string author_hex = evmc::hex(makeAddressFromByte(0xF0));

    ASSERT_TRUE(addScalarConnector(io_context, registry, "TIME", author_hex, 0x11));
    ASSERT_TRUE(addScalarConnector(io_context, registry, "PITCH", author_hex, 0x12));

    const chain::Address left_address = makeAddressFromByte(0x21);
    ConnectorRecord left = makeConnectorRecord("LEFT", author_hex);
    addDimension(left, "TIME");
    addDimension(left, "PITCH");
    ASSERT_TRUE(runAwaitable(io_context, registry.addConnector(left_address, std::move(left))));

    const chain::Address right_address = makeAddressFromByte(0x22);
    ConnectorRecord right = makeConnectorRecord("RIGHT", author_hex);
    addDimension(right, "PITCH");
    addDimension(right, "TIME");
    ASSERT_TRUE(runAwaitable(io_context, registry.addConnector(right_address, std::move(right))));

    const auto left_hash = runAwaitable(io_context, registry.getFormatHash("LEFT"));
    const auto right_hash = runAwaitable(io_context, registry.getFormatHash("RIGHT"));
    ASSERT_TRUE(left_hash.has_value());
    ASSERT_TRUE(right_hash.has_value());

    EXPECT_TRUE(chain::equalBytes32(*left_hash, *right_hash));
    const evmc::bytes32 expected_left = expectedFormatHash({
        {"TIME", pathHash({0})},
        {"PITCH", pathHash({0})}
    });
    const evmc::bytes32 expected_right = expectedFormatHash({
        {"PITCH", pathHash({0})},
        {"TIME", pathHash({0})}
    });

    EXPECT_TRUE(chain::equalBytes32(*left_hash, expected_left));
    EXPECT_TRUE(chain::equalBytes32(*right_hash, expected_right));

    const auto left_connectors = getAllFormatConnectors(io_context, registry, *left_hash);
    EXPECT_TRUE(containsName(left_connectors, "LEFT"));
    EXPECT_TRUE(containsName(left_connectors, "RIGHT"));
}

TEST_F(UnitTest, Registry_FormatHash_IsPathSensitiveAcrossBindingSlots)
{
    asio::io_context io_context;
    registry::Registry registry(io_context);

    const std::string author_hex = evmc::hex(makeAddressFromByte(0xE0));

    ASSERT_TRUE(addScalarConnector(io_context, registry, "PITCH", author_hex, 0x31));
    ASSERT_TRUE(addScalarConnector(io_context, registry, "BASE2", author_hex, 0x32, 2));

    const chain::Address slot0_address = makeAddressFromByte(0x41);
    ConnectorRecord slot0 = makeConnectorRecord("BIND_SLOT0", author_hex);
    addDimension(slot0, "BASE2", {{"0", "PITCH"}});
    ASSERT_TRUE(runAwaitable(io_context, registry.addConnector(slot0_address, std::move(slot0))));

    const chain::Address slot1_address = makeAddressFromByte(0x42);
    ConnectorRecord slot1 = makeConnectorRecord("BIND_SLOT1", author_hex);
    addDimension(slot1, "BASE2", {{"1", "PITCH"}});
    ASSERT_TRUE(runAwaitable(io_context, registry.addConnector(slot1_address, std::move(slot1))));

    const auto slot0_hash = runAwaitable(io_context, registry.getFormatHash("BIND_SLOT0"));
    const auto slot1_hash = runAwaitable(io_context, registry.getFormatHash("BIND_SLOT1"));
    ASSERT_TRUE(slot0_hash.has_value());
    ASSERT_TRUE(slot1_hash.has_value());

    EXPECT_FALSE(chain::equalBytes32(*slot0_hash, *slot1_hash));

    const auto slot0_labels = runAwaitable(io_context, registry.getScalarLabelsByFormatHash(*slot0_hash));
    const auto slot1_labels = runAwaitable(io_context, registry.getScalarLabelsByFormatHash(*slot1_hash));
    ASSERT_TRUE(slot0_labels.has_value());
    ASSERT_TRUE(slot1_labels.has_value());
    EXPECT_EQ(scalarNamesFromLabels(*slot0_labels), scalarNamesFromLabels(*slot1_labels));

    EXPECT_TRUE(containsScalarLabel(*slot0_labels, "PITCH", pathHash({0})));
    EXPECT_TRUE(containsScalarLabel(*slot0_labels, "BASE2", pathHash({1})));

    EXPECT_TRUE(containsScalarLabel(*slot1_labels, "BASE2", pathHash({0})));
    EXPECT_TRUE(containsScalarLabel(*slot1_labels, "PITCH", pathHash({0})));
}

TEST_F(UnitTest, Registry_FormatHash_MatchesForSeparateConnectorsWithSameProducedLabels)
{
    asio::io_context io_context;
    registry::Registry registry(io_context);

    const std::string author_hex = evmc::hex(makeAddressFromByte(0xD0));

    ASSERT_TRUE(addScalarConnector(io_context, registry, "TIME", author_hex, 0x51));
    ASSERT_TRUE(addScalarConnector(io_context, registry, "PITCH", author_hex, 0x52));

    const chain::Address first_address = makeAddressFromByte(0x61);
    ConnectorRecord first = makeConnectorRecord("SAME_A", author_hex);
    addDimension(first, "TIME");
    addDimension(first, "PITCH");
    ASSERT_TRUE(runAwaitable(io_context, registry.addConnector(first_address, std::move(first))));

    const chain::Address second_address = makeAddressFromByte(0x62);
    ConnectorRecord second = makeConnectorRecord("SAME_B", author_hex);
    addDimension(second, "TIME");
    addDimension(second, "PITCH");
    ASSERT_TRUE(runAwaitable(io_context, registry.addConnector(second_address, std::move(second))));

    const auto first_hash = runAwaitable(io_context, registry.getFormatHash("SAME_A"));
    const auto second_hash = runAwaitable(io_context, registry.getFormatHash("SAME_B"));
    ASSERT_TRUE(first_hash.has_value());
    ASSERT_TRUE(second_hash.has_value());

    EXPECT_TRUE(chain::equalBytes32(*first_hash, *second_hash));

    const auto connectors = getAllFormatConnectors(io_context, registry, *first_hash);
    EXPECT_EQ(connectors.size(), 2u);
    EXPECT_TRUE(containsName(connectors, "SAME_A"));
    EXPECT_TRUE(containsName(connectors, "SAME_B"));
}

TEST_F(UnitTest, Registry_FormatHash_RejectsSecondConnectorWithSameName)
{
    asio::io_context io_context;
    registry::Registry registry(io_context);

    const std::string author_hex = evmc::hex(makeAddressFromByte(0xC0));

    ASSERT_TRUE(addScalarConnector(io_context, registry, "TIME", author_hex, 0x71));
    ASSERT_TRUE(addScalarConnector(io_context, registry, "PITCH", author_hex, 0x72));

    const chain::Address first_address = makeAddressFromByte(0x73);
    ConnectorRecord first = makeConnectorRecord("DUP", author_hex);
    addDimension(first, "TIME");
    ASSERT_TRUE(runAwaitable(io_context, registry.addConnector(first_address, std::move(first))));

    const chain::Address second_address = makeAddressFromByte(0x74);
    ConnectorRecord second = makeConnectorRecord("DUP", author_hex);
    addDimension(second, "PITCH");
    EXPECT_FALSE(runAwaitable(io_context, registry.addConnector(second_address, std::move(second))));

    const auto first_hash = runAwaitable(io_context, registry.getFormatHash("DUP"));
    const auto second_hash = runAwaitable(io_context, registry.getFormatHash("DUP"));
    ASSERT_TRUE(first_hash.has_value());
    ASSERT_TRUE(second_hash.has_value());
    EXPECT_TRUE(chain::equalBytes32(*second_hash, *first_hash));
}

TEST_F(UnitTest, Registry_AddConnector_AllowsAddressReuseAcrossDifferentNames)
{
    asio::io_context io_context;
    registry::Registry registry(io_context);

    const std::string author_hex = evmc::hex(makeAddressFromByte(0xC1));

    const chain::Address reused_address = makeAddressFromByte(0xC2);
    ConnectorRecord first = makeConnectorRecord("ADDR_A", author_hex);
    addDimension(first, "");
    ASSERT_TRUE(runAwaitable(io_context, registry.addConnector(reused_address, std::move(first))));

    ConnectorRecord second = makeConnectorRecord("ADDR_B", author_hex);
    addDimension(second, "");
    EXPECT_TRUE(runAwaitable(io_context, registry.addConnector(reused_address, std::move(second))));

    const auto first_hash = runAwaitable(io_context, registry.getFormatHash("ADDR_A"));
    const auto second_hash = runAwaitable(io_context, registry.getFormatHash("ADDR_B"));
    EXPECT_TRUE(first_hash.has_value());
    EXPECT_TRUE(second_hash.has_value());
}

TEST_F(UnitTest, Registry_FormatHash_IgnoresScalarMultiplicity)
{
    asio::io_context io_context;
    registry::Registry registry(io_context);

    const std::string author_hex = evmc::hex(makeAddressFromByte(0xB0));

    ASSERT_TRUE(addScalarConnector(io_context, registry, "PITCH", author_hex, 0x81));

    const chain::Address one_address = makeAddressFromByte(0x82);
    ConnectorRecord one = makeConnectorRecord("ONE_PITCH", author_hex);
    addDimension(one, "PITCH");
    ASSERT_TRUE(runAwaitable(io_context, registry.addConnector(one_address, std::move(one))));

    const chain::Address two_address = makeAddressFromByte(0x83);
    ConnectorRecord two = makeConnectorRecord("TWO_PITCH", author_hex);
    addDimension(two, "PITCH");
    addDimension(two, "PITCH");
    ASSERT_TRUE(runAwaitable(io_context, registry.addConnector(two_address, std::move(two))));

    const auto one_hash = runAwaitable(io_context, registry.getFormatHash("ONE_PITCH"));
    const auto two_hash = runAwaitable(io_context, registry.getFormatHash("TWO_PITCH"));
    ASSERT_TRUE(one_hash.has_value());
    ASSERT_TRUE(two_hash.has_value());

    EXPECT_TRUE(chain::equalBytes32(*one_hash, *two_hash));

    const evmc::bytes32 expected_one = expectedFormatHash({
        {"PITCH", pathHash({0})}
    });
    const evmc::bytes32 expected_two = expectedFormatHash({
        {"PITCH", pathHash({0})},
        {"PITCH", pathHash({0})}
    });
    EXPECT_TRUE(chain::equalBytes32(*one_hash, expected_one));
    EXPECT_TRUE(chain::equalBytes32(*two_hash, expected_two));

    const auto two_labels = runAwaitable(io_context, registry.getScalarLabelsByFormatHash(*two_hash));
    ASSERT_TRUE(two_labels.has_value());
    EXPECT_EQ(two_labels->size(), 1u);
    EXPECT_EQ(two_labels->at(0).scalar, "PITCH");
}

TEST_F(UnitTest, Registry_FormatHash_MatchesForSameScalarNamesWhenTailLabelsMatch)
{
    asio::io_context io_context;
    registry::Registry registry(io_context);

    const std::string author_hex = evmc::hex(makeAddressFromByte(0xA0));

    ASSERT_TRUE(addScalarConnector(io_context, registry, "TIME", author_hex, 0x91));
    ASSERT_TRUE(addScalarConnector(io_context, registry, "PITCH", author_hex, 0x92));
    ASSERT_TRUE(addScalarConnector(io_context, registry, "BASE2", author_hex, 0x93, 2));

    const chain::Address direct_address = makeAddressFromByte(0x94);
    ConnectorRecord direct = makeConnectorRecord("DIRECT", author_hex);
    addDimension(direct, "TIME");
    addDimension(direct, "PITCH");
    ASSERT_TRUE(runAwaitable(io_context, registry.addConnector(direct_address, std::move(direct))));

    const chain::Address bound_address = makeAddressFromByte(0x95);
    ConnectorRecord bound = makeConnectorRecord("BOUND", author_hex);
    addDimension(bound, "BASE2", {{"0", "TIME"}, {"1", "PITCH"}});
    ASSERT_TRUE(runAwaitable(io_context, registry.addConnector(bound_address, std::move(bound))));

    const auto direct_hash = runAwaitable(io_context, registry.getFormatHash("DIRECT"));
    const auto bound_hash = runAwaitable(io_context, registry.getFormatHash("BOUND"));
    ASSERT_TRUE(direct_hash.has_value());
    ASSERT_TRUE(bound_hash.has_value());

    EXPECT_TRUE(chain::equalBytes32(*direct_hash, *bound_hash));

    const auto direct_labels = runAwaitable(io_context, registry.getScalarLabelsByFormatHash(*direct_hash));
    const auto bound_labels = runAwaitable(io_context, registry.getScalarLabelsByFormatHash(*bound_hash));
    ASSERT_TRUE(direct_labels.has_value());
    ASSERT_TRUE(bound_labels.has_value());
    EXPECT_EQ(scalarNamesFromLabels(*direct_labels), scalarNamesFromLabels(*bound_labels));

    const auto format_connectors = getAllFormatConnectors(io_context, registry, *direct_hash);
    EXPECT_TRUE(containsName(format_connectors, "DIRECT"));
    EXPECT_TRUE(containsName(format_connectors, "BOUND"));
}

TEST_F(UnitTest, Registry_AddConnectorsBatch_AllOrNothingRejectsEntireBatch)
{
    asio::io_context io_context;
    registry::Registry registry(io_context);

    const std::string author_hex = evmc::hex(makeAddressFromByte(0x9A));

    const chain::Address valid_address = makeAddressFromByte(0x9B);
    ConnectorRecord valid = makeConnectorRecord("BATCH_VALID_AON", author_hex);
    addDimension(valid, "");

    const chain::Address invalid_address = makeAddressFromByte(0x9C);
    ConnectorRecord invalid = makeConnectorRecord("BATCH_INVALID_AON", author_hex);
    // Invalid: zero dimensions.

    std::vector<std::pair<chain::Address, ConnectorRecord>> batch;
    batch.emplace_back(valid_address, std::move(valid));
    batch.emplace_back(invalid_address, std::move(invalid));

    EXPECT_FALSE(runAwaitable(io_context, registry.addConnectorsBatch(std::move(batch), true)));
    EXPECT_FALSE(runAwaitable(io_context, registry.getConnectorRecordHandle("BATCH_VALID_AON")).has_value());
}

TEST_F(UnitTest, Registry_AddConnectorsBatch_PartialModeKeepsValidItems)
{
    asio::io_context io_context;
    registry::Registry registry(io_context);

    const std::string author_hex = evmc::hex(makeAddressFromByte(0x8A));

    const chain::Address valid_address = makeAddressFromByte(0x8B);
    ConnectorRecord valid = makeConnectorRecord("BATCH_VALID_PARTIAL", author_hex);
    addDimension(valid, "");

    const chain::Address invalid_address = makeAddressFromByte(0x8C);
    ConnectorRecord invalid = makeConnectorRecord("BATCH_INVALID_PARTIAL", author_hex);
    // Invalid: zero dimensions.

    std::vector<std::pair<chain::Address, ConnectorRecord>> batch;
    batch.emplace_back(valid_address, std::move(valid));
    batch.emplace_back(invalid_address, std::move(invalid));

    EXPECT_FALSE(runAwaitable(io_context, registry.addConnectorsBatch(std::move(batch), false)));
    EXPECT_TRUE(runAwaitable(io_context, registry.getConnectorRecordHandle("BATCH_VALID_PARTIAL")).has_value());
    EXPECT_FALSE(runAwaitable(io_context, registry.getConnectorRecordHandle("BATCH_INVALID_PARTIAL")).has_value());
}

TEST_F(UnitTest, Registry_AddConnectorsBatch_ResolvesDependenciesWithinBatchOrder)
{
    asio::io_context io_context;
    registry::Registry registry(io_context);

    const std::string author_hex = evmc::hex(makeAddressFromByte(0x7A));

    const chain::Address base_address = makeAddressFromByte(0x7B);
    ConnectorRecord base = makeConnectorRecord("BATCH_BASE", author_hex);
    addDimension(base, "");

    const chain::Address derived_address = makeAddressFromByte(0x7C);
    ConnectorRecord derived = makeConnectorRecord("BATCH_DERIVED", author_hex);
    addDimension(derived, "BATCH_BASE");

    std::vector<std::pair<chain::Address, ConnectorRecord>> batch;
    batch.emplace_back(base_address, std::move(base));
    batch.emplace_back(derived_address, std::move(derived));

    EXPECT_TRUE(runAwaitable(io_context, registry.addConnectorsBatch(std::move(batch), true)));
    EXPECT_TRUE(runAwaitable(io_context, registry.getConnectorRecordHandle("BATCH_BASE")).has_value());
    EXPECT_TRUE(runAwaitable(io_context, registry.getConnectorRecordHandle("BATCH_DERIVED")).has_value());
}

TEST_F(UnitTest, Registry_AddConnector_IsIdempotentForExactDuplicateAndRejectsPayloadConflict)
{
    asio::io_context io_context;
    registry::Registry registry(io_context);
    const std::string author_hex = evmc::hex(makeAddressFromByte(0x71));
    const chain::Address connector_address = makeAddressFromByte(0x72);

    ConnectorRecord first = makeConnectorRecord("IDEMPOTENT_CONNECTOR", author_hex);
    addDimension(first, "");
    ASSERT_TRUE(runAwaitable(io_context, registry.addConnector(connector_address, first)));

    ConnectorRecord exact_duplicate = makeConnectorRecord("IDEMPOTENT_CONNECTOR", author_hex);
    addDimension(exact_duplicate, "");
    EXPECT_TRUE(runAwaitable(io_context, registry.addConnector(connector_address, exact_duplicate)));

    ConnectorRecord payload_mismatch = makeConnectorRecord("IDEMPOTENT_CONNECTOR", author_hex);
    payload_mismatch.set_author(evmc::hex(makeAddressFromByte(0x73)));
    addDimension(payload_mismatch, "");
    EXPECT_FALSE(runAwaitable(io_context, registry.addConnector(connector_address, payload_mismatch)));
}

TEST_F(UnitTest, Registry_AddConnector_TreatsStaticRiDifferencesAsEquivalentPayload)
{
    asio::io_context io_context;
    registry::Registry registry(io_context);
    const std::string author_hex = evmc::hex(makeAddressFromByte(0x7C));
    const chain::Address connector_address = makeAddressFromByte(0x7D);

    ConnectorRecord first = makeConnectorRecord("STATIC_RI_EQ", author_hex);
    addDimension(first, "");
    (*first.mutable_connector()->mutable_static_ri())[0].set_start_point(1);
    (*first.mutable_connector()->mutable_static_ri())[0].set_transformation_shift(2);
    ASSERT_TRUE(runAwaitable(io_context, registry.addConnector(connector_address, first)));

    ConnectorRecord static_ri_variant = makeConnectorRecord("STATIC_RI_EQ", author_hex);
    addDimension(static_ri_variant, "");
    (*static_ri_variant.mutable_connector()->mutable_static_ri())[0].set_start_point(101);
    (*static_ri_variant.mutable_connector()->mutable_static_ri())[0].set_transformation_shift(202);
    EXPECT_TRUE(runAwaitable(io_context, registry.addConnector(connector_address, static_ri_variant)));
}

TEST_F(UnitTest, Registry_AddConnector_AllowsAddressReuseAcrossNames)
{
    asio::io_context io_context;
    registry::Registry registry(io_context);

    const std::string author_hex = evmc::hex(makeAddressFromByte(0x74));
    const chain::Address shared_address = makeAddressFromByte(0x75);

    ConnectorRecord first = makeConnectorRecord("ADDR_REUSE_A", author_hex);
    addDimension(first, "");
    ASSERT_TRUE(runAwaitable(io_context, registry.addConnector(shared_address, first)));

    ConnectorRecord second = makeConnectorRecord("ADDR_REUSE_B", author_hex);
    addDimension(second, "");
    EXPECT_TRUE(runAwaitable(io_context, registry.addConnector(shared_address, second)));
}

TEST_F(UnitTest, Registry_AddTransformation_IsIdempotentForExactDuplicateAndRejectsConflicts)
{
    asio::io_context io_context;
    registry::Registry registry(io_context);

    const std::string author_hex = evmc::hex(makeAddressFromByte(0x76));
    const chain::Address transformation_address = makeAddressFromByte(0x77);

    TransformationRecord first = makeTransformationRecord("IDEMPOTENT_TRANSFORMATION", author_hex);
    ASSERT_TRUE(runAwaitable(io_context, registry.addTransformation(transformation_address, first)));

    TransformationRecord exact_duplicate = makeTransformationRecord("IDEMPOTENT_TRANSFORMATION", author_hex);
    EXPECT_TRUE(runAwaitable(io_context, registry.addTransformation(transformation_address, exact_duplicate)));

    TransformationRecord payload_mismatch =
        makeTransformationRecord("IDEMPOTENT_TRANSFORMATION", evmc::hex(makeAddressFromByte(0x78)));
    EXPECT_FALSE(runAwaitable(io_context, registry.addTransformation(transformation_address, payload_mismatch)));

    TransformationRecord different_name_same_address =
        makeTransformationRecord("IDEMPOTENT_TRANSFORMATION_OTHER", author_hex);
    EXPECT_TRUE(runAwaitable(io_context, registry.addTransformation(transformation_address, different_name_same_address)));
}

TEST_F(UnitTest, Registry_AddCondition_IsIdempotentForExactDuplicateAndRejectsConflicts)
{
    asio::io_context io_context;
    registry::Registry registry(io_context);

    const std::string author_hex = evmc::hex(makeAddressFromByte(0x79));
    const chain::Address condition_address = makeAddressFromByte(0x7A);

    ConditionRecord first = makeConditionRecord("IDEMPOTENT_CONDITION", author_hex);
    ASSERT_TRUE(runAwaitable(io_context, registry.addCondition(condition_address, first)));

    ConditionRecord exact_duplicate = makeConditionRecord("IDEMPOTENT_CONDITION", author_hex);
    EXPECT_TRUE(runAwaitable(io_context, registry.addCondition(condition_address, exact_duplicate)));

    ConditionRecord payload_mismatch =
        makeConditionRecord("IDEMPOTENT_CONDITION", evmc::hex(makeAddressFromByte(0x7B)));
    EXPECT_FALSE(runAwaitable(io_context, registry.addCondition(condition_address, payload_mismatch)));

    ConditionRecord different_name_same_address =
        makeConditionRecord("IDEMPOTENT_CONDITION_OTHER", author_hex);
    EXPECT_TRUE(runAwaitable(io_context, registry.addCondition(condition_address, different_name_same_address)));
}


TEST_F(UnitTest, Registry_AddTransformation_StripsSolSrcAndKeepsArgsCount)
{
    asio::io_context io_context;
    registry::Registry registry(io_context);

    const std::string author_hex = evmc::hex(makeAddressFromByte(0xA1));
    TransformationRecord record = makeTransformationRecord("RT_TRANSFORM", author_hex);
    record.mutable_transformation()->set_sol_src("return x + args[0] + args[2];");
    record.mutable_transformation()->set_args_count(3);

    ASSERT_TRUE(runAwaitable(io_context, registry.addTransformation(makeAddressFromByte(0x01), record)));

    const auto handle = runAwaitable(io_context, registry.getTransformationRecordHandle("RT_TRANSFORM"));
    ASSERT_TRUE(handle.has_value());
    ASSERT_TRUE(*handle);

    EXPECT_EQ((*handle)->transformation().name(), "RT_TRANSFORM");
    EXPECT_EQ((*handle)->author(), author_hex);
    EXPECT_EQ((*handle)->transformation().args_count(), 3u);
    // sol_src is local-only and must never be mirrored in the registry.
    EXPECT_TRUE((*handle)->transformation().sol_src().empty());
}

TEST_F(UnitTest, Registry_AddCondition_StripsSolSrcAndKeepsArgsCount)
{
    asio::io_context io_context;
    registry::Registry registry(io_context);

    const std::string author_hex = evmc::hex(makeAddressFromByte(0xB2));
    ConditionRecord record = makeConditionRecord("RT_CONDITION", author_hex);
    record.mutable_condition()->set_sol_src("return args[0] > 0;");
    record.mutable_condition()->set_args_count(1);

    ASSERT_TRUE(runAwaitable(io_context, registry.addCondition(makeAddressFromByte(0x02), record)));

    const auto handle = runAwaitable(io_context, registry.getConditionRecordHandle("RT_CONDITION"));
    ASSERT_TRUE(handle.has_value());
    ASSERT_TRUE(*handle);

    EXPECT_EQ((*handle)->condition().name(), "RT_CONDITION");
    EXPECT_EQ((*handle)->author(), author_hex);
    EXPECT_EQ((*handle)->condition().args_count(), 1u);
    EXPECT_TRUE((*handle)->condition().sol_src().empty());
}

TEST_F(UnitTest, SQLiteRegistryStore_Connector_ColumnRoundTrip)
{
    registry::SQLiteRegistryStore store("");

    const std::string author_hex = evmc::hex(makeAddressFromByte(0xC3));
    ConnectorRecord record = makeConnectorRecord("RT_CONNECTOR", author_hex);
    auto * connector = record.mutable_connector();
    connector->set_condition_name("RT_COND");
    connector->add_condition_args(7);
    connector->add_condition_args(-3);

    auto * dimension0 = connector->add_dimensions();
    dimension0->set_composite("COMPOSITE_A");
    (*dimension0->mutable_bindings())["0"] = "TARGET_X";
    (*dimension0->mutable_bindings())["2"] = "TARGET_Y";
    auto * op_add = dimension0->add_transformations();
    op_add->set_name("OP_ADD");
    op_add->add_args(11);
    op_add->add_args(22);
    auto * op_mul = dimension0->add_transformations();
    op_mul->set_name("OP_MUL");

    auto * dimension1 = connector->add_dimensions();
    dimension1->set_composite("");

    RunningInstance running_instance;
    running_instance.set_start_point(5);
    running_instance.set_transformation_shift(9);
    (*connector->mutable_static_ri())[3] = running_instance;

    ASSERT_TRUE(store.addConnector(makeAddressFromByte(0x10), record, evmc::bytes32{}, {}));

    const auto handle = store.getConnectorRecordHandle("RT_CONNECTOR");
    ASSERT_TRUE(handle.has_value());
    ASSERT_TRUE(*handle);
    const Connector & out = (*handle)->connector();

    EXPECT_EQ(out.name(), "RT_CONNECTOR");
    EXPECT_EQ((*handle)->author(), author_hex);
    EXPECT_EQ(out.condition_name(), "RT_COND");

    ASSERT_EQ(out.condition_args_size(), 2);
    EXPECT_EQ(out.condition_args(0), 7);
    EXPECT_EQ(out.condition_args(1), -3);

    ASSERT_EQ(out.dimensions_size(), 2);
    const auto & out_dim0 = out.dimensions(0);
    EXPECT_EQ(out_dim0.composite(), "COMPOSITE_A");

    ASSERT_EQ(out_dim0.transformations_size(), 2);
    EXPECT_EQ(out_dim0.transformations(0).name(), "OP_ADD");
    ASSERT_EQ(out_dim0.transformations(0).args_size(), 2);
    EXPECT_EQ(out_dim0.transformations(0).args(0), 11);
    EXPECT_EQ(out_dim0.transformations(0).args(1), 22);
    EXPECT_EQ(out_dim0.transformations(1).name(), "OP_MUL");
    EXPECT_EQ(out_dim0.transformations(1).args_size(), 0);

    ASSERT_EQ(out_dim0.bindings().size(), 2u);
    EXPECT_EQ(out_dim0.bindings().at("0"), "TARGET_X");
    EXPECT_EQ(out_dim0.bindings().at("2"), "TARGET_Y");

    EXPECT_EQ(out.dimensions(1).composite(), "");

    ASSERT_EQ(out.static_ri().size(), 1u);
    ASSERT_EQ(out.static_ri().count(3), 1u);
    EXPECT_EQ(out.static_ri().at(3).start_point(), 5u);
    EXPECT_EQ(out.static_ri().at(3).transformation_shift(), 9u);
}
