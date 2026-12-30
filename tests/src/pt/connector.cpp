#include "unit-tests.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

using namespace dcn;
using namespace dcn::parse;
using namespace dcn::tests;

namespace
{
    Connector makeConnectorSample()
    {
        Connector connector;
        connector.set_name("connector_beta");

        auto * dim0 = connector.add_dimensions();
        dim0->set_composite("comp_a");
        (*dim0->mutable_bindings())["0"] = "comp_slot_a";
        auto * tx0 = dim0->add_transformations();
        tx0->set_name("transform_a");
        tx0->add_args(1);

        auto * dim1 = connector.add_dimensions();
        dim1->set_composite("comp_b");
        (*dim1->mutable_bindings())["1"] = "comp_slot_b";
        auto * tx1 = dim1->add_transformations();
        tx1->set_name("transform_b");
        tx1->add_args(2);
        tx1->add_args(3);
        connector.set_condition_name("condition_check");
        connector.add_condition_args(1);
        connector.add_condition_args(2);
        return connector;
    }

    ConnectorRecord makeConnectorRecordSample()
    {
        ConnectorRecord record;
        *record.mutable_connector() = makeConnectorSample();
        record.set_author("0xabc123");
        return record;
    }

    void expectEqual(const TransformationDef & lhs, const TransformationDef & rhs)
    {
        ASSERT_EQ(lhs.name(), rhs.name());
        ASSERT_EQ(lhs.args_size(), rhs.args_size());
        for(int i = 0; i < lhs.args_size(); ++i)
        {
            EXPECT_EQ(lhs.args(i), rhs.args(i));
        }
    }

    void expectEqual(const Dimension & lhs, const Dimension & rhs)
    {
        EXPECT_EQ(lhs.composite(), rhs.composite());
        ASSERT_EQ(lhs.bindings_size(), rhs.bindings_size());
        for(const auto & [slot, composite] : lhs.bindings())
        {
            const auto it = rhs.bindings().find(slot);
            ASSERT_NE(it, rhs.bindings().end());
            EXPECT_EQ(it->second, composite);
        }
        ASSERT_EQ(lhs.transformations_size(), rhs.transformations_size());
        for(int i = 0; i < lhs.transformations_size(); ++i)
        {
            expectEqual(lhs.transformations(i), rhs.transformations(i));
        }
    }

    void expectEqual(const Connector & lhs, const Connector & rhs)
    {
        ASSERT_EQ(lhs.name(), rhs.name());
        ASSERT_EQ(lhs.dimensions_size(), rhs.dimensions_size());
        for(int i = 0; i < lhs.dimensions_size(); ++i)
        {
            expectEqual(lhs.dimensions(i), rhs.dimensions(i));
        }

        ASSERT_EQ(lhs.condition_name(), rhs.condition_name());
        ASSERT_EQ(lhs.condition_args_size(), rhs.condition_args_size());
        for(int i = 0; i < lhs.condition_args_size(); ++i)
        {
            EXPECT_EQ(lhs.condition_args(i), rhs.condition_args(i));
        }
    }

    void expectEqual(const ConnectorRecord & lhs, const ConnectorRecord & rhs)
    {
        expectEqual(lhs.connector(), rhs.connector());
        EXPECT_EQ(lhs.author(), rhs.author());
    }
}

TEST_F(UnitTest, Connector_ParseFromJson_JsonAndProtobufMatch)
{
    json json_input = {
        {"name", "connector_beta"},
        {"dimensions", json::array({
            json{
                {"composite", "comp_a"},
                {"bindings", json{{"0", "comp_slot_a"}}},
                {"transformations", json::array({
                    json{{"name", "transform_a"}, {"args", json::array({1})}}
                })}
            },
            json{
                {"composite", "comp_b"},
                {"bindings", json{{"1", "comp_slot_b"}}},
                {"transformations", json::array({
                    json{{"name", "transform_b"}, {"args", json::array({2, 3})}}
                })}
            }
        })},
        {"condition_name", "condition_check"},
        {"condition_args", json::array({1, 2})}
    };

    auto json_connector = parseFromJson<Connector>(json_input, use_json);
    auto protobuf_connector = parseFromJson<Connector>(json_input.dump(), use_protobuf);

    ASSERT_TRUE(json_connector.has_value());
    ASSERT_TRUE(protobuf_connector.has_value());
    expectEqual(*json_connector, *protobuf_connector);
}

TEST_F(UnitTest, Connector_ParseToJson_RoundTripAcrossParsers)
{
    Connector connector = makeConnectorSample();

    auto json_out = parseToJson(connector, use_json);
    auto protobuf_out = parseToJson(connector, use_protobuf);

    ASSERT_TRUE(json_out.has_value());
    ASSERT_TRUE(protobuf_out.has_value());

    auto from_json_via_protobuf = parseFromJson<Connector>(json_out->dump(), use_protobuf);
    auto from_protobuf_via_json = parseFromJson<Connector>(json::parse(*protobuf_out), use_json);

    ASSERT_TRUE(from_json_via_protobuf.has_value());
    ASSERT_TRUE(from_protobuf_via_json.has_value());
    expectEqual(connector, *from_json_via_protobuf);
    expectEqual(connector, *from_protobuf_via_json);
}

TEST_F(UnitTest, Connector_ParseFromJson_RejectsLegacySlotBindings)
{
    json json_input = {
        {"name", "connector_beta"},
        {"dimensions", json::array({
            json{
                {"composite", "comp_a"},
                {"slot_bindings", json{{"0", "TIME"}}},
                {"transformations", json::array()}
            }
        })},
        {"condition_name", ""},
        {"condition_args", json::array()}
    };

    auto connector = parseFromJson<Connector>(json_input, use_json);
    ASSERT_FALSE(connector.has_value());
}

TEST_F(UnitTest, Connector_ParseFromJson_RejectsNonIntegerTransformationArgs)
{
    json json_input = {
        {"name", "connector_beta"},
        {"dimensions", json::array({
            json{
                {"composite", ""},
                {"transformations", json::array({
                    json{{"name", "transform_a"}, {"args", json::array({"bad"})}}
                })}
            }
        })},
        {"condition_name", ""},
        {"condition_args", json::array()}
    };

    auto connector = parseFromJson<Connector>(json_input, use_json);
    ASSERT_FALSE(connector.has_value());
}

TEST_F(UnitTest, Connector_ParseFromJson_RejectsOutOfRangeConditionArgs)
{
    json json_input = {
        {"name", "connector_beta"},
        {"dimensions", json::array({
            json{
                {"composite", ""},
                {"transformations", json::array()}
            }
        })},
        {"condition_name", "condition_check"},
        {"condition_args", json::array({2147483648})}
    };

    auto connector = parseFromJson<Connector>(json_input, use_json);
    ASSERT_FALSE(connector.has_value());
}

TEST_F(UnitTest, Connector_ParseFromJson_RejectsScalarDimensionBindings)
{
    json json_input = {
        {"name", "connector_beta"},
        {"dimensions", json::array({
            json{
                {"composite", ""},
                {"bindings", json{{"0", "comp_slot_a"}}},
                {"transformations", json::array()}
            }
        })},
        {"condition_name", ""},
        {"condition_args", json::array()}
    };

    auto connector = parseFromJson<Connector>(json_input, use_json);
    ASSERT_FALSE(connector.has_value());
    EXPECT_EQ(connector.error().kind, ParseError::Kind::INVALID_VALUE);
}

TEST_F(UnitTest, Connector_ParseFromJson_RejectsNonCanonicalBindingSlotKey)
{
    json json_input = {
        {"name", "connector_beta"},
        {"dimensions", json::array({
            json{
                {"composite", "comp_a"},
                {"bindings", json{{"01", "comp_slot_a"}}},
                {"transformations", json::array()}
            }
        })},
        {"condition_name", ""},
        {"condition_args", json::array()}
    };

    auto connector = parseFromJson<Connector>(json_input, use_json);
    ASSERT_FALSE(connector.has_value());
    EXPECT_EQ(connector.error().kind, ParseError::Kind::INVALID_VALUE);
}

TEST_F(UnitTest, Connector_ParseFromJson_RejectsConnectorWithoutDimensionsAtParseBoundary)
{
    json json_input = {
        {"name", "connector_without_dimensions"},
        {"dimensions", json::array()},
        {"condition_name", ""},
        {"condition_args", json::array()}
    };

    auto json_connector = parseFromJson<Connector>(json_input, use_json);
    ASSERT_FALSE(json_connector.has_value());
    EXPECT_EQ(json_connector.error().kind, ParseError::Kind::INVALID_VALUE);

    auto protobuf_connector = parseFromJson<Connector>(json_input.dump(), use_protobuf);
    ASSERT_FALSE(protobuf_connector.has_value());
    EXPECT_EQ(protobuf_connector.error().kind, ParseError::Kind::INVALID_VALUE);
}

TEST_F(UnitTest, Connector_ParseFromJson_AcceptsStaticRiAtRootAndLastLocalPosition)
{
    json json_input = {
        {"name", "connector_static_ri_boundary_ok"},
        {"dimensions", json::array({
            json{
                {"composite", ""},
                {"transformations", json::array()}
            },
            json{
                {"composite", ""},
                {"transformations", json::array()}
            }
        })},
        {"condition_name", ""},
        {"condition_args", json::array()},
        {"static_ri", json::object({
            {"0", json{{"start_point", 3}, {"transformation_shift", 4}}},
            {"2", json{{"start_point", 7}, {"transformation_shift", 8}}}
        })}
    };

    auto json_connector = parseFromJson<Connector>(json_input, use_json);
    auto protobuf_connector = parseFromJson<Connector>(json_input.dump(), use_protobuf);

    ASSERT_TRUE(json_connector.has_value());
    ASSERT_TRUE(protobuf_connector.has_value());
    ASSERT_EQ(json_connector->static_ri_size(), 2);
    ASSERT_EQ(protobuf_connector->static_ri_size(), 2);

    const auto json_root = json_connector->static_ri().find(0);
    const auto json_last = json_connector->static_ri().find(2);
    ASSERT_NE(json_root, json_connector->static_ri().end());
    ASSERT_NE(json_last, json_connector->static_ri().end());
    EXPECT_EQ(json_root->second.start_point(), 3);
    EXPECT_EQ(json_root->second.transformation_shift(), 4);
    EXPECT_EQ(json_last->second.start_point(), 7);
    EXPECT_EQ(json_last->second.transformation_shift(), 8);
}

TEST_F(UnitTest, Connector_ParseFromJson_AcceptsPartialStaticRiMap)
{
    json json_input = {
        {"name", "connector_static_ri_partial_ok"},
        {"dimensions", json::array({
            json{
                {"composite", ""},
                {"transformations", json::array()}
            },
            json{
                {"composite", ""},
                {"transformations", json::array()}
            },
            json{
                {"composite", ""},
                {"transformations", json::array()}
            }
        })},
        {"condition_name", ""},
        {"condition_args", json::array()},
        {"static_ri", json::object({
            {"2", json{{"start_point", 11}, {"transformation_shift", 12}}}
        })}
    };

    auto json_connector = parseFromJson<Connector>(json_input, use_json);
    auto protobuf_connector = parseFromJson<Connector>(json_input.dump(), use_protobuf);

    ASSERT_TRUE(json_connector.has_value());
    ASSERT_TRUE(protobuf_connector.has_value());
    ASSERT_EQ(json_connector->static_ri_size(), 1);
    ASSERT_EQ(protobuf_connector->static_ri_size(), 1);

    const auto json_entry = json_connector->static_ri().find(2);
    const auto protobuf_entry = protobuf_connector->static_ri().find(2);
    ASSERT_NE(json_entry, json_connector->static_ri().end());
    ASSERT_NE(protobuf_entry, protobuf_connector->static_ri().end());
    EXPECT_EQ(json_entry->second.start_point(), 11);
    EXPECT_EQ(json_entry->second.transformation_shift(), 12);
    EXPECT_EQ(protobuf_entry->second.start_point(), 11);
    EXPECT_EQ(protobuf_entry->second.transformation_shift(), 12);
}

TEST_F(UnitTest, Connector_ParseFromJson_AcceptsStaticRiKeyBeyondLocalDimensionCount)
{
    json json_input = {
        {"name", "connector_static_ri_oob"},
        {"dimensions", json::array({
            json{
                {"composite", ""},
                {"transformations", json::array()}
            }
        })},
        {"condition_name", ""},
        {"condition_args", json::array()},
        {"static_ri", json::object({
            {"2", json{{"start_point", 1}, {"transformation_shift", 2}}}
        })}
    };

    auto json_connector = parseFromJson<Connector>(json_input, use_json);
    ASSERT_TRUE(json_connector.has_value());
    ASSERT_EQ(json_connector->static_ri_size(), 1);
    const auto json_entry = json_connector->static_ri().find(2);
    ASSERT_NE(json_entry, json_connector->static_ri().end());
    EXPECT_EQ(json_entry->second.start_point(), 1);
    EXPECT_EQ(json_entry->second.transformation_shift(), 2);

    auto protobuf_connector = parseFromJson<Connector>(json_input.dump(), use_protobuf);
    ASSERT_TRUE(protobuf_connector.has_value());
    ASSERT_EQ(protobuf_connector->static_ri_size(), 1);
    const auto protobuf_entry = protobuf_connector->static_ri().find(2);
    ASSERT_NE(protobuf_entry, protobuf_connector->static_ri().end());
    EXPECT_EQ(protobuf_entry->second.start_point(), 1);
    EXPECT_EQ(protobuf_entry->second.transformation_shift(), 2);
}

TEST_F(UnitTest, Connector_ParseFromJson_RejectsNonCanonicalStaticRiKey)
{
    json json_input = {
        {"name", "connector_static_ri_bad_key"},
        {"dimensions", json::array({
            json{
                {"composite", ""},
                {"transformations", json::array()}
            }
        })},
        {"condition_name", ""},
        {"condition_args", json::array()},
        {"static_ri", json::object({
            {"01", json{{"start_point", 1}, {"transformation_shift", 2}}}
        })}
    };

    auto connector = parseFromJson<Connector>(json_input, use_json);
    ASSERT_FALSE(connector.has_value());
    EXPECT_EQ(connector.error().kind, ParseError::Kind::INVALID_VALUE);
}

TEST_F(UnitTest, Connector_ParseFromJson_DuplicateStaticRiKeyInRawJson_UsesSingleMapEntry)
{
    const std::string raw_json_input = R"JSON(
{
  "name": "connector_static_ri_duplicate_key",
  "dimensions": [
    {
      "composite": "",
      "transformations": []
    }
  ],
  "condition_name": "",
  "condition_args": [],
  "static_ri": {
    "0": {"start_point": 1, "transformation_shift": 2},
    "0": {"start_point": 9, "transformation_shift": 10}
  }
}
)JSON";

    auto json_connector = parseFromJson<Connector>(json::parse(raw_json_input), use_json);
    auto protobuf_connector = parseFromJson<Connector>(raw_json_input, use_protobuf);

    ASSERT_TRUE(json_connector.has_value());
    ASSERT_FALSE(protobuf_connector.has_value());
    EXPECT_EQ(protobuf_connector.error().kind, ParseError::Kind::INVALID_VALUE);
    ASSERT_EQ(json_connector->static_ri_size(), 1);

    const auto json_it = json_connector->static_ri().find(0);
    ASSERT_NE(json_it, json_connector->static_ri().end());

    EXPECT_EQ(json_it->second.start_point(), 9);
    EXPECT_EQ(json_it->second.transformation_shift(), 10);
}

TEST_F(UnitTest, ConnectorRecord_ParseFromJson_JsonAndProtobufMatch)
{
    json json_connector = {
        {"name", "connector_beta"},
        {"dimensions", json::array({
            json{
                {"composite", "comp_a"},
                {"bindings", json{{"0", "comp_slot_a"}}},
                {"transformations", json::array({
                    json{{"name", "transform_a"}, {"args", json::array({1})}}
                })}
            },
            json{
                {"composite", "comp_b"},
                {"bindings", json{{"1", "comp_slot_b"}}},
                {"transformations", json::array({
                    json{{"name", "transform_b"}, {"args", json::array({2, 3})}}
                })}
            }
        })},
        {"condition_name", "condition_check"},
        {"condition_args", json::array({1, 2})}
    };
    json json_input = {
        {"connector", json_connector},
        {"author", "0xabc123"}
    };

    auto json_record = parseFromJson<ConnectorRecord>(json_input, use_json);
    auto protobuf_record = parseFromJson<ConnectorRecord>(json_input.dump(), use_protobuf);

    ASSERT_TRUE(json_record.has_value());
    ASSERT_TRUE(protobuf_record.has_value());
    expectEqual(*json_record, *protobuf_record);
}

TEST_F(UnitTest, ConnectorRecord_ParseToJson_RoundTripAcrossParsers)
{
    ConnectorRecord record = makeConnectorRecordSample();

    auto json_out = parseToJson(record, use_json);
    auto protobuf_out = parseToJson(record, use_protobuf);

    ASSERT_TRUE(json_out.has_value());
    ASSERT_TRUE(protobuf_out.has_value());

    auto from_json_via_protobuf = parseFromJson<ConnectorRecord>(json_out->dump(), use_protobuf);
    auto from_protobuf_via_json = parseFromJson<ConnectorRecord>(json::parse(*protobuf_out), use_json);

    ASSERT_TRUE(from_json_via_protobuf.has_value());
    ASSERT_TRUE(from_protobuf_via_json.has_value());
    expectEqual(record, *from_json_via_protobuf);
    expectEqual(record, *from_protobuf_via_json);
}

namespace
{
    // makeConnectorSample with a negative condition argument and two static running instances
    // whose fields need two, three and one bytes.
    Connector makeEncodingSample()
    {
        Connector connector = makeConnectorSample();
        connector.set_condition_args(1, -2);
        (*connector.mutable_static_ri())[0].set_start_point(5);
        (*connector.mutable_static_ri())[300].set_start_point(70000);
        (*connector.mutable_static_ri())[300].set_transformation_shift(2);
        return connector;
    }

    // Dependency i of the sample, in definition order, at the address whose bytes are all i + 1.
    pt::DependencyAddresses sampleAddresses(const Connector & connector)
    {
        pt::DependencyAddresses addresses;
        std::uint8_t next = 1;
        for(const auto & key : connectorDependencies(connector))
        {
            chain::Address address{};
            std::fill_n(address.bytes, 20, next++);
            addresses.emplace(key, address);
        }
        return addresses;
    }
}

TEST_F(UnitTest, Connector_Validate_AcceptsAWellFormedConnector)
{
    EXPECT_TRUE(validateConnector(makeConnectorSample()));
    EXPECT_TRUE(validateConnector(makeEncodingSample()));
}

// The bytes RegistryBase.publishConnector takes, as ConnectorBase lays them out; the expected
// value comes from the reference encoder that predicted every connector address of the gas
// benchmark (.agent/bin/bench_v4_plan.py).
TEST_F(UnitTest, Connector_DefinitionEncoding_FollowsTheProtocolLayout)
{
    const Connector connector = makeEncodingSample();
    const auto encoded = encodeConnectorDefinition(connector, sampleAddresses(connector));
    ASSERT_TRUE(encoded) << encoded.error().message;
    EXPECT_EQ(chain::bytesToHex(encoded->bytes),
        "0x07000101010101010101010101010101010101010101000202020202020202020202020202020202020202000303030303030303030303030303"
        "030303030303000404040404040404040404040404040404040404010505050505050505050505050505050505050505010606060606060606060606"
        "060606060606060606020707070707070707070707070707070707070707060200000001fffffffe0200010401000000010100000201010502000000"
        "020000000301000103000209000000000500012c01117002");
    EXPECT_EQ(encoded->dependency_names, (std::vector<std::string>{
        "comp_a", "comp_b", "comp_slot_a", "comp_slot_b", "transform_a", "transform_b", "condition_check"}));
}

TEST_F(UnitTest, Connector_DefinitionEncoding_BindsEveryExecutionInput)
{
    const Connector connector = makeEncodingSample();
    const pt::DependencyAddresses addresses = sampleAddresses(connector);
    const auto encoded = encodeConnectorDefinition(connector, addresses);
    ASSERT_TRUE(encoded);

    const auto differs = [&](const Connector & changed)
    {
        const auto other = encodeConnectorDefinition(changed, addresses);
        ASSERT_TRUE(other);
        EXPECT_NE(encoded->bytes, other->bytes);
    };
    auto changed = connector;
    changed.set_condition_args(0, -1);
    differs(changed);
    changed = connector;
    changed.mutable_dimensions(0)->mutable_transformations(0)->set_args(0, 2);
    differs(changed);
    changed = connector;
    (*changed.mutable_static_ri())[1].set_start_point(3);
    differs(changed);
    changed = connector;
    (*changed.mutable_dimensions(0)->mutable_bindings())["0"] = "comp_slot_b";
    changed.mutable_dimensions(1)->mutable_bindings()->clear();
    (*changed.mutable_dimensions(1)->mutable_bindings())["1"] = "comp_slot_a";
    differs(changed);

    auto moved = addresses;
    moved.begin()->second.bytes[0] ^= 0xFF;
    const auto relocated = encodeConnectorDefinition(connector, moved);
    ASSERT_TRUE(relocated);
    EXPECT_NE(encoded->bytes, relocated->bytes);

    auto missing = addresses;
    missing.erase(missing.begin());
    EXPECT_FALSE(encodeConnectorDefinition(connector, missing));
    changed = connector;
    changed.mutable_dimensions(0)->mutable_transformations(0)->set_args(0, -1);
    EXPECT_FALSE(validateConnector(changed));
}

// A definition whose clone args cannot fit EIP-170's code size limit is refused before it is sent,
// as ConnectorBase.build would refuse it.
TEST_F(UnitTest, Connector_DefinitionEncoding_RefusesACloneLargerThanTheCodeSizeLimit)
{
    Connector connector = makeEncodingSample();
    const pt::DependencyAddresses addresses = sampleAddresses(connector);
    const std::string transformation = connector.dimensions(0).transformations(0).name();
    // Each operation takes 2 + 4 * 255 bytes: 24 of them exceed MAX_CLONE_ARGS on their own.
    for(int i = 0; i < 24; ++i)
    {
        auto * operation = connector.mutable_dimensions(0)->add_transformations();
        operation->set_name(transformation);
        for(int arg = 0; arg < 255; ++arg) operation->add_args(arg);
    }
    ASSERT_TRUE(validateConnector(connector));
    const auto encoded = encodeConnectorDefinition(connector, addresses);
    ASSERT_FALSE(encoded);
    EXPECT_EQ(encoded.error().kind, ParseError::Kind::INVALID_VALUE);
    EXPECT_NE(encoded.error().message.find("too large"), std::string::npos) << encoded.error().message;
}

TEST_F(UnitTest, Connector_Validate_EnforcesTheDefinitionLimits)
{
    const auto refused = [](const Connector & connector) { EXPECT_FALSE(validateConnector(connector)); };

    Connector connector;
    connector.set_name("limits");
    for(int i = 0; i < 255; ++i) connector.add_dimensions();
    EXPECT_TRUE(validateConnector(connector));
    connector.add_dimensions();
    refused(connector);

    connector = makeConnectorSample();
    for(int i = 0; i < 255; ++i) connector.mutable_dimensions(0)->add_transformations()->set_name("transform_a");
    refused(connector);

    connector = makeConnectorSample();
    for(int i = 0; i < 255; ++i) connector.mutable_dimensions(0)->mutable_transformations(0)->add_args(0);
    refused(connector);

    connector = makeConnectorSample();
    (*connector.mutable_dimensions(0)->mutable_bindings())["65536"] = "comp_slot_a";
    refused(connector);

    connector = makeConnectorSample();
    for(int i = 0; i < 254; ++i) connector.add_condition_args(0);
    refused(connector);
}

TEST_F(UnitTest, Connector_Validate_RejectsNonNumericBindingSlots)
{
    Connector connector = makeConnectorSample();
    connector.mutable_dimensions(0)->clear_bindings();
    (*connector.mutable_dimensions(0)->mutable_bindings())["dim:0"] = "comp_slot_a";

    auto validated = validateConnector(connector);
    EXPECT_FALSE(validated.has_value());
}

TEST_F(UnitTest, Connector_Validate_RejectsConnectorWithoutDimensions)
{
    Connector connector;
    connector.set_name("connector_without_dimensions");

    auto validated = validateConnector(connector);
    ASSERT_FALSE(validated.has_value());
    EXPECT_EQ(validated.error().kind, ParseError::Kind::INVALID_VALUE);
}

TEST_F(UnitTest, Connector_Validate_RejectsInvalidContractIdentifier)
{
    Connector connector = makeConnectorSample();
    connector.set_name("bad.connector");

    auto validated = validateConnector(connector);
    ASSERT_FALSE(validated.has_value());
    EXPECT_EQ(validated.error().kind, ParseError::Kind::INVALID_VALUE);
}

TEST_F(UnitTest, Connector_Validate_RejectsReservedKeywordContractIdentifier)
{
    Connector connector = makeConnectorSample();
    connector.set_name("mapping");

    auto validated = validateConnector(connector);
    ASSERT_FALSE(validated.has_value());
    EXPECT_EQ(validated.error().kind, ParseError::Kind::INVALID_VALUE);
}

TEST_F(UnitTest, Connector_Validate_RejectsTransformationWithEmptyName)
{
    Connector connector = makeConnectorSample();
    connector.mutable_dimensions(0)->mutable_transformations(0)->set_name("");

    auto validated = validateConnector(connector);
    ASSERT_FALSE(validated.has_value());
    EXPECT_EQ(validated.error().kind, ParseError::Kind::INVALID_VALUE);
}

TEST_F(UnitTest, Connector_Validate_RejectsCanonicalDuplicateBindingSlots)
{
    Connector connector = makeConnectorSample();
    connector.mutable_dimensions(0)->clear_bindings();
    (*connector.mutable_dimensions(0)->mutable_bindings())["1"] = "comp_slot_a";
    (*connector.mutable_dimensions(0)->mutable_bindings())["01"] = "comp_slot_b";

    auto validated = validateConnector(connector);
    EXPECT_FALSE(validated.has_value());
}

TEST_F(UnitTest, Connector_Validate_RejectsInvalidCompositeConnectorIdentifier)
{
    Connector connector = makeConnectorSample();
    connector.mutable_dimensions(0)->set_composite("bad-composite");

    auto validated = validateConnector(connector);
    ASSERT_FALSE(validated.has_value());
    EXPECT_EQ(validated.error().kind, ParseError::Kind::INVALID_VALUE);
}

TEST_F(UnitTest, Connector_Validate_RejectsInvalidBindingTargetIdentifier)
{
    Connector connector = makeConnectorSample();
    connector.mutable_dimensions(0)->clear_bindings();
    (*connector.mutable_dimensions(0)->mutable_bindings())["0"] = "bad\"target\\name\nline";

    auto validated = validateConnector(connector);
    ASSERT_FALSE(validated.has_value());
    EXPECT_EQ(validated.error().kind, ParseError::Kind::INVALID_VALUE);
}

TEST_F(UnitTest, Connector_Validate_RejectsReservedKeywordBindingTargetIdentifier)
{
    Connector connector = makeConnectorSample();
    connector.mutable_dimensions(0)->clear_bindings();
    (*connector.mutable_dimensions(0)->mutable_bindings())["0"] = "mapping";

    auto validated = validateConnector(connector);
    ASSERT_FALSE(validated.has_value());
    EXPECT_EQ(validated.error().kind, ParseError::Kind::INVALID_VALUE);
}
