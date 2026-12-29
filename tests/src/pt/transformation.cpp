#include "unit-tests.hpp"
#include "solidity_identifier.hpp"
#include "entity_source.hpp"

using namespace dcn;
using namespace dcn::parse;
using namespace dcn::tests;

namespace
{
    Transformation makeTransformationSample()
    {
        Transformation transformation;
        transformation.set_name("transform_add");
        transformation.set_sol_src("return x + args[0];");
        return transformation;
    }

    TransformationRecord makeTransformationRecordSample()
    {
        TransformationRecord record;
        *record.mutable_transformation() = makeTransformationSample();
        record.set_author("0xabc123");
        return record;
    }

    // Compares the chain-derivable identity. sol_src is a local-only deploy input that the
    // use_json serializer intentionally drops, so it is not part of this equality.
    void expectEqual(const Transformation & lhs, const Transformation & rhs)
    {
        ASSERT_EQ(lhs.name(), rhs.name());
        ASSERT_EQ(lhs.args_count(), rhs.args_count());
    }

    void expectEqual(const TransformationRecord & lhs, const TransformationRecord & rhs)
    {
        expectEqual(lhs.transformation(), rhs.transformation());
        EXPECT_EQ(lhs.author(), rhs.author());
    }
}

TEST_F(UnitTest, Transformation_ParseFromJson_JsonAndProtobufMatch)
{
    json json_input = {
        {"name", "transform_add"},
        {"sol_src", "return x + args[0];"}
    };

    auto json_transformation = parseFromJson<Transformation>(json_input, use_json);
    auto protobuf_transformation = parseFromJson<Transformation>(json_input.dump(), use_protobuf);

    ASSERT_TRUE(json_transformation.has_value());
    ASSERT_TRUE(protobuf_transformation.has_value());
    expectEqual(*json_transformation, *protobuf_transformation);
}

TEST_F(UnitTest, Transformation_ParseToJson_RoundTripAcrossParsers)
{
    Transformation transformation = makeTransformationSample();

    auto json_out = parseToJson(transformation, use_json);
    auto protobuf_out = parseToJson(transformation, use_protobuf);

    ASSERT_TRUE(json_out.has_value());
    ASSERT_TRUE(protobuf_out.has_value());

    auto from_json_via_protobuf = parseFromJson<Transformation>(json_out->dump(), use_protobuf);
    auto from_protobuf_via_json = parseFromJson<Transformation>(json::parse(*protobuf_out), use_json);

    ASSERT_TRUE(from_json_via_protobuf.has_value());
    ASSERT_TRUE(from_protobuf_via_json.has_value());
    expectEqual(transformation, *from_json_via_protobuf);
    expectEqual(transformation, *from_protobuf_via_json);
}

TEST_F(UnitTest, TransformationRecord_ParseFromJson_JsonAndProtobufMatch)
{
    json json_transformation = {
        {"name", "transform_add"},
        {"sol_src", "return x + args[0];"}
    };
    json json_input = {
        {"transformation", json_transformation},
        {"author", "0xabc123"}
    };

    auto json_record = parseFromJson<TransformationRecord>(json_input, use_json);
    auto protobuf_record = parseFromJson<TransformationRecord>(json_input.dump(), use_protobuf);

    ASSERT_TRUE(json_record.has_value());
    ASSERT_TRUE(protobuf_record.has_value());
    expectEqual(*json_record, *protobuf_record);
}

TEST_F(UnitTest, TransformationRecord_ParseToJson_RoundTripAcrossParsers)
{
    TransformationRecord record = makeTransformationRecordSample();

    auto json_out = parseToJson(record, use_json);
    auto protobuf_out = parseToJson(record, use_protobuf);

    ASSERT_TRUE(json_out.has_value());
    ASSERT_TRUE(protobuf_out.has_value());

    auto from_json_via_protobuf = parseFromJson<TransformationRecord>(json_out->dump(), use_protobuf);
    auto from_protobuf_via_json = parseFromJson<TransformationRecord>(json::parse(*protobuf_out), use_json);

    ASSERT_TRUE(from_json_via_protobuf.has_value());
    ASSERT_TRUE(from_protobuf_via_json.has_value());
    expectEqual(record, *from_json_via_protobuf);
    expectEqual(record, *from_protobuf_via_json);
}

TEST_F(UnitTest, Transformation_ParseToJson_UseJsonDropsSolSrcExposesArgsCount)
{
    Transformation transformation = makeTransformationSample();
    transformation.set_args_count(1);

    auto json_out = parseToJson(transformation, use_json);
    ASSERT_TRUE(json_out.has_value());

    EXPECT_FALSE(json_out->contains("sol_src"));
    ASSERT_TRUE(json_out->contains("args_count"));
    EXPECT_EQ((*json_out)["args_count"].get<std::uint32_t>(), 1u);
}

TEST_F(UnitTest, Transformation_UseProtobuf_PreservesSolSrcForLocalStorage)
{
    Transformation transformation = makeTransformationSample();

    auto protobuf_out = parseToJson(transformation, use_protobuf);
    ASSERT_TRUE(protobuf_out.has_value());

    auto parsed = parseFromJson<Transformation>(*protobuf_out, use_protobuf);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->sol_src(), transformation.sol_src());
}

TEST_F(UnitTest, Transformation_RuntimeCode_IsNullInTheResponseAndAbsentFromDefinitionsWhenUnset)
{
    Transformation transformation = makeTransformationSample();

    // Unset, the response carries null and a definition bound into an artifact hash is unchanged.
    const auto plain_json = parseToJson(transformation, use_json);
    const auto plain_protobuf = parseToJson(transformation, use_protobuf);
    ASSERT_TRUE(plain_json.has_value());
    ASSERT_TRUE(plain_protobuf.has_value());
    ASSERT_TRUE(plain_json->contains("runtime_code"));
    EXPECT_TRUE((*plain_json)["runtime_code"].is_null());
    EXPECT_EQ(plain_protobuf->find("runtime_code"), std::string::npos);

    transformation.set_runtime_code("0x6001");
    const auto coded = parseToJson(transformation, use_json);
    ASSERT_TRUE(coded.has_value());
    EXPECT_EQ((*coded)["runtime_code"], "0x6001");
}

TEST_F(UnitTest, Transformation_ConstructSolidityCode_UsesConstructorPattern)
{
    Transformation transformation = makeTransformationSample();
    transformation.set_args_count(1);
    auto solidity_result = constructTransformationSolidityCode(transformation);
    ASSERT_TRUE(solidity_result.has_value());
    const std::string & solidity = solidity_result->code;

    // The constructor binds the content hash; kind, name and argument count are code constants.
    EXPECT_NE(solidity.find(
        "constructor(bytes32 contentHash_) TransformationBase(contentHash_){}\n"
        "function identity() external view returns (uint8, uint64, string memory, bytes32){bytes32 h = _contentHash; "
        "assembly (\"memory-safe\"){let p := mload(0x40) mstore(p, 1) mstore(add(p, 0x20), PT_ENTITY_VERSION) "
        "mstore(add(p, 0x40), 0x80) mstore(add(p, 0x60), h) mstore(add(p, 0x80), 13) mstore(add(p, 0xa0), 0x7472616e73666f726d5f61646400000000000000000000000000000000000000) return(p, 0xc0)}}\n"
        "function getArgsCount() public pure override returns (uint32){return 1;}\n"
        "function _runImpl("), std::string::npos);
    EXPECT_EQ(solidity.find("function initialize(address registryAddr) external initializer"), std::string::npos);
    EXPECT_EQ(solidity.find("__TransformationBase_init"), std::string::npos);
}

TEST_F(UnitTest, Transformation_EntityIdentityFunction_ReturnsEveryWordOfTheName)
{
    // Head: kind, version, the name's offset, the content hash; then the name's length and its words.
    EXPECT_EQ(pt::entityIdentityFunction(pt::EntityKind::TRANSFORMATION, "a_transformation_name_of_forty_chars_abc"),
        "function identity() external view returns (uint8, uint64, string memory, bytes32){bytes32 h = _contentHash; "
        "assembly (\"memory-safe\"){let p := mload(0x40) mstore(p, 1) mstore(add(p, 0x20), PT_ENTITY_VERSION) "
        "mstore(add(p, 0x40), 0x80) mstore(add(p, 0x60), h) mstore(add(p, 0x80), 40) mstore(add(p, 0xa0), 0x615f7472616e73666f726d6174696f6e5f6e616d655f6f665f666f7274795f63) mstore(add(p, 0xc0), 0x686172735f616263000000000000000000000000000000000000000000000000) return(p, 0xe0)}}\n");
}

TEST_F(UnitTest, Transformation_ConstructSolidityCode_LocatesTheFunctionBody)
{
    const Transformation transformation = makeTransformationSample();
    const auto generated = constructTransformationSolidityCode(transformation);
    ASSERT_TRUE(generated.has_value());

    EXPECT_EQ(generated->code.substr(generated->body_begin, transformation.sol_src().size()), transformation.sol_src());
    EXPECT_EQ(generated->code[generated->block_begin], '{');
    EXPECT_EQ(generated->code[generated->block_end - 1], '}');
    EXPECT_NE(generated->code.rfind("returns (uint32){", generated->block_begin), std::string::npos);
    EXPECT_EQ(generated->code.substr(generated->block_end), "\n}");
}

TEST_F(UnitTest, Transformation_ConstructSolidityCode_RejectsInvalidContractIdentifier)
{
    Transformation transformation = makeTransformationSample();
    transformation.set_name("bad-name");

    const auto solidity_result = constructTransformationSolidityCode(transformation);
    ASSERT_FALSE(solidity_result.has_value());
    EXPECT_EQ(solidity_result.error().kind, ParseError::Kind::INVALID_VALUE);
}

TEST_F(UnitTest, Transformation_ConstructSolidityCode_RejectsReservedKeywordContractIdentifier)
{
    Transformation transformation = makeTransformationSample();
    transformation.set_name("contract");

    const auto solidity_result = constructTransformationSolidityCode(transformation);
    ASSERT_FALSE(solidity_result.has_value());
    EXPECT_EQ(solidity_result.error().kind, ParseError::Kind::INVALID_VALUE);
}

TEST_F(UnitTest, Transformation_ConstructSolidityCode_TakesArgsCountUpToTheLimit)
{
    Transformation transformation = makeTransformationSample();
    transformation.set_args_count(pt::MAX_ENTITY_ARGS_COUNT);
    const auto accepted = constructTransformationSolidityCode(transformation);
    ASSERT_TRUE(accepted.has_value());
    EXPECT_NE(accepted->code.find(std::format("returns (uint32){{return {};}}", pt::MAX_ENTITY_ARGS_COUNT)), std::string::npos);

    transformation.set_args_count(pt::MAX_ENTITY_ARGS_COUNT + 1);
    const auto refused = constructTransformationSolidityCode(transformation);
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error().kind, ParseError::Kind::INVALID_VALUE);
}

TEST_F(UnitTest, Transformation_ConstructSolidityCode_RefusesABodyWithDirectionControls)
{
    Transformation transformation = makeTransformationSample();
    // U+202E RIGHT-TO-LEFT OVERRIDE inside a comment.
    transformation.set_sol_src("return x; /* \xE2\x80\xAE */");
    const auto refused = constructTransformationSolidityCode(transformation);
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error().kind, ParseError::Kind::INVALID_VALUE);
}

TEST_F(UnitTest, SolidityIdentifier_RejectsSpecialFunctionKeywords)
{
    EXPECT_FALSE(pt::isValidSolidityIdentifier("constructor"));
    EXPECT_FALSE(pt::isValidSolidityIdentifier("fallback"));
    EXPECT_FALSE(pt::isValidSolidityIdentifier("receive"));
}

TEST_F(UnitTest, SolidityIdentifier_RejectsErrorHandlingKeywords)
{
    EXPECT_FALSE(pt::isValidSolidityIdentifier("revert"));
    EXPECT_FALSE(pt::isValidSolidityIdentifier("require"));
    EXPECT_FALSE(pt::isValidSolidityIdentifier("assert"));
    EXPECT_FALSE(pt::isValidSolidityIdentifier("error"));
}

TEST_F(UnitTest, SolidityIdentifier_RejectsBuiltinGlobalIdentifiers)
{
    EXPECT_FALSE(pt::isValidSolidityIdentifier("block"));
    EXPECT_FALSE(pt::isValidSolidityIdentifier("msg"));
    EXPECT_FALSE(pt::isValidSolidityIdentifier("tx"));
}

TEST_F(UnitTest, SolidityIdentifier_RejectsAssemblyKeyword)
{
    EXPECT_FALSE(pt::isValidSolidityIdentifier("assembly"));
}

TEST_F(UnitTest, EntityBodyText_RefusesControlsAndOversizedBodies)
{
    EXPECT_FALSE(pt::checkEntityBodyText("return x;").has_value());
    EXPECT_FALSE(pt::checkEntityBodyText("\tuint32 y = x;\r\n// caf\xC3\xA9\nreturn y;").has_value());

    // The literal's own terminating NUL, kept by the explicit length, is line 2, column 2.
    const auto nul = pt::checkEntityBodyText(std::string("return x;\ny", 12));
    ASSERT_TRUE(nul.has_value());
    EXPECT_NE(nul->find("line 2, column 2"), std::string::npos);
    EXPECT_TRUE(pt::checkEntityBodyText("return x;\x1B[2J").has_value());
    EXPECT_TRUE(pt::checkEntityBodyText("return x;\x7F").has_value());
    for(const std::string control : {"\xD8\x9C", "\xE2\x80\x8E", "\xE2\x80\x8F", "\xE2\x80\xAA", "\xE2\x80\xAE", "\xE2\x81\xA6", "\xE2\x81\xA9"})
    {
        EXPECT_TRUE(pt::checkEntityBodyText("return x; // " + control).has_value());
    }
    // Not a direction control: U+2030 PER MILLE SIGN shares the first two bytes.
    EXPECT_FALSE(pt::checkEntityBodyText("// \xE2\x80\xB0").has_value());

    EXPECT_FALSE(pt::checkEntityBodyText(std::string(pt::MAX_ENTITY_BODY_BYTES, ' ')).has_value());
    EXPECT_TRUE(pt::checkEntityBodyText(std::string(pt::MAX_ENTITY_BODY_BYTES + 1, ' ')).has_value());
}
