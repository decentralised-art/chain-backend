#include "unit-tests.hpp"

using namespace dcn;
using namespace dcn::parse;
using namespace dcn::tests;

namespace
{
    Condition makeConditionSample()
    {
        Condition condition;
        condition.set_name("condition_check");
        condition.set_sol_src("return true;");
        return condition;
    }

    ConditionRecord makeConditionRecordSample()
    {
        ConditionRecord record;
        *record.mutable_condition() = makeConditionSample();
        record.set_author("0xabc123");
        return record;
    }

    // Compares the chain-derivable identity. sol_src is a local-only deploy input that the
    // use_json serializer intentionally drops, so it is not part of this equality.
    void expectEqual(const Condition & lhs, const Condition & rhs)
    {
        ASSERT_EQ(lhs.name(), rhs.name());
        ASSERT_EQ(lhs.args_count(), rhs.args_count());
    }

    void expectEqual(const ConditionRecord & lhs, const ConditionRecord & rhs)
    {
        expectEqual(lhs.condition(), rhs.condition());
        EXPECT_EQ(lhs.author(), rhs.author());
    }
}

TEST_F(UnitTest, Condition_ParseFromJson_JsonAndProtobufMatch)
{
    json json_input = {
        {"name", "condition_check"},
        {"sol_src", "return true;"}
    };

    auto json_condition = parseFromJson<Condition>(json_input, use_json);
    auto protobuf_condition = parseFromJson<Condition>(json_input.dump(), use_protobuf);

    ASSERT_TRUE(json_condition.has_value());
    ASSERT_TRUE(protobuf_condition.has_value());
    expectEqual(*json_condition, *protobuf_condition);
}

TEST_F(UnitTest, Condition_ParseToJson_RoundTripAcrossParsers)
{
    Condition condition = makeConditionSample();

    auto json_out = parseToJson(condition, use_json);
    auto protobuf_out = parseToJson(condition, use_protobuf);

    ASSERT_TRUE(json_out.has_value());
    ASSERT_TRUE(protobuf_out.has_value());

    auto from_json_via_protobuf = parseFromJson<Condition>(json_out->dump(), use_protobuf);
    auto from_protobuf_via_json = parseFromJson<Condition>(json::parse(*protobuf_out), use_json);

    ASSERT_TRUE(from_json_via_protobuf.has_value());
    ASSERT_TRUE(from_protobuf_via_json.has_value());
    expectEqual(condition, *from_json_via_protobuf);
    expectEqual(condition, *from_protobuf_via_json);
}

TEST_F(UnitTest, ConditionRecord_ParseFromJson_JsonAndProtobufMatch)
{
    json json_condition = {
        {"name", "condition_check"},
        {"sol_src", "return true;"}
    };
    json json_input = {
        {"condition", json_condition},
        {"author", "0xabc123"}
    };

    auto json_record = parseFromJson<ConditionRecord>(json_input, use_json);
    auto protobuf_record = parseFromJson<ConditionRecord>(json_input.dump(), use_protobuf);

    ASSERT_TRUE(json_record.has_value());
    ASSERT_TRUE(protobuf_record.has_value());
    expectEqual(*json_record, *protobuf_record);
}

TEST_F(UnitTest, ConditionRecord_ParseToJson_RoundTripAcrossParsers)
{
    ConditionRecord record = makeConditionRecordSample();

    auto json_out = parseToJson(record, use_json);
    auto protobuf_out = parseToJson(record, use_protobuf);

    ASSERT_TRUE(json_out.has_value());
    ASSERT_TRUE(protobuf_out.has_value());

    auto from_json_via_protobuf = parseFromJson<ConditionRecord>(json_out->dump(), use_protobuf);
    auto from_protobuf_via_json = parseFromJson<ConditionRecord>(json::parse(*protobuf_out), use_json);

    ASSERT_TRUE(from_json_via_protobuf.has_value());
    ASSERT_TRUE(from_protobuf_via_json.has_value());
    expectEqual(record, *from_json_via_protobuf);
    expectEqual(record, *from_protobuf_via_json);
}

TEST_F(UnitTest, Condition_ParseToJson_UseJsonDropsSolSrcExposesArgsCount)
{
    Condition condition = makeConditionSample();
    condition.set_args_count(2);

    auto json_out = parseToJson(condition, use_json);
    ASSERT_TRUE(json_out.has_value());

    EXPECT_FALSE(json_out->contains("sol_src"));
    ASSERT_TRUE(json_out->contains("args_count"));
    EXPECT_EQ((*json_out)["args_count"].get<std::uint32_t>(), 2u);
}

TEST_F(UnitTest, Condition_UseProtobuf_PreservesSolSrcForLocalStorage)
{
    Condition condition = makeConditionSample();

    auto protobuf_out = parseToJson(condition, use_protobuf);
    ASSERT_TRUE(protobuf_out.has_value());

    auto parsed = parseFromJson<Condition>(*protobuf_out, use_protobuf);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->sol_src(), condition.sol_src());
}

TEST_F(UnitTest, Condition_RuntimeCode_IsNullInTheResponseAndAbsentFromDefinitionsWhenUnset)
{
    Condition condition = makeConditionSample();

    // Unset, the response carries null and a definition bound into an artifact hash is unchanged.
    const auto plain_json = parseToJson(condition, use_json);
    const auto plain_protobuf = parseToJson(condition, use_protobuf);
    ASSERT_TRUE(plain_json.has_value());
    ASSERT_TRUE(plain_protobuf.has_value());
    ASSERT_TRUE(plain_json->contains("runtime_code"));
    EXPECT_TRUE((*plain_json)["runtime_code"].is_null());
    EXPECT_EQ(plain_protobuf->find("runtime_code"), std::string::npos);

    condition.set_runtime_code("0x6001");
    const auto coded = parseToJson(condition, use_json);
    ASSERT_TRUE(coded.has_value());
    EXPECT_EQ((*coded)["runtime_code"], "0x6001");
}

TEST_F(UnitTest, Condition_ConstructSolidityCode_UsesConstructorPattern)
{
    Condition condition = makeConditionSample();
    auto solidity_result = constructConditionSolidityCode(condition);
    ASSERT_TRUE(solidity_result.has_value());
    const std::string & solidity = solidity_result->code;

    // The constructor binds the content hash; kind, name and argument count are code constants.
    EXPECT_NE(solidity.find(
        "constructor(bytes32 contentHash_) ConditionBase(contentHash_){}\n"
        "function identity() external view returns (uint8, uint64, string memory, bytes32){bytes32 h = _contentHash; "
        "assembly (\"memory-safe\"){let p := mload(0x40) mstore(p, 2) mstore(add(p, 0x20), PT_ENTITY_VERSION) "
        "mstore(add(p, 0x40), 0x80) mstore(add(p, 0x60), h) mstore(add(p, 0x80), 15) mstore(add(p, 0xa0), 0x636f6e646974696f6e5f636865636b0000000000000000000000000000000000) return(p, 0xc0)}}\n"
        "function getArgsCount() public pure override returns (uint32){return 0;}\n"
        "function check("), std::string::npos);
    EXPECT_EQ(solidity.find("function initialize(address registryAddr) external initializer"), std::string::npos);
    EXPECT_EQ(solidity.find("__ConditionBase_init"), std::string::npos);
}

TEST_F(UnitTest, Condition_ConstructSolidityCode_RejectsInvalidContractIdentifier)
{
    Condition condition = makeConditionSample();
    condition.set_name("bad name");

    const auto solidity_result = constructConditionSolidityCode(condition);
    ASSERT_FALSE(solidity_result.has_value());
    EXPECT_EQ(solidity_result.error().kind, ParseError::Kind::INVALID_VALUE);
}

TEST_F(UnitTest, Condition_ConstructSolidityCode_RejectsReservedKeywordContractIdentifier)
{
    Condition condition = makeConditionSample();
    condition.set_name("function");

    const auto solidity_result = constructConditionSolidityCode(condition);
    ASSERT_FALSE(solidity_result.has_value());
    EXPECT_EQ(solidity_result.error().kind, ParseError::Kind::INVALID_VALUE);
}

TEST_F(UnitTest, Condition_ConstructSolidityCode_TakesArgsCountUpToTheLimit)
{
    Condition condition = makeConditionSample();
    condition.set_args_count(pt::MAX_ENTITY_ARGS_COUNT);
    const auto accepted = constructConditionSolidityCode(condition);
    ASSERT_TRUE(accepted.has_value());
    EXPECT_NE(accepted->code.find(std::format("returns (uint32){{return {};}}", pt::MAX_ENTITY_ARGS_COUNT)), std::string::npos);

    condition.set_args_count(pt::MAX_ENTITY_ARGS_COUNT + 1);
    const auto refused = constructConditionSolidityCode(condition);
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error().kind, ParseError::Kind::INVALID_VALUE);
}

TEST_F(UnitTest, Condition_ConstructSolidityCode_LocatesTheFunctionBodyAfterTheArgumentCheck)
{
    const Condition condition = makeConditionSample();
    const auto generated = constructConditionSolidityCode(condition);
    ASSERT_TRUE(generated.has_value());

    EXPECT_EQ(generated->code.substr(generated->body_begin, condition.sol_src().size()), condition.sol_src());
    EXPECT_EQ(generated->code[generated->block_begin], '{');
    EXPECT_EQ(generated->code[generated->block_end - 1], '}');
    const std::string_view check = std::string_view(generated->code).substr(generated->block_begin, generated->body_begin - generated->block_begin);
    EXPECT_NE(check.find("if(args.length != getArgsCount()) revert ArgumentCountMismatch();"), std::string_view::npos);
}
