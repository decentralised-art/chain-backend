#include "unit-tests.hpp"

#include "events_test_harness.hpp"
#include "registry_events.hpp"

using namespace dcn;
using namespace dcn::tests;
using namespace dcn::tests::events_harness;

namespace
{
    // An EntityPublished log of `author` with `data`.
    events::RawChainLog publishedLog(const chain::Address & author, std::string data, const bool removed = false)
    {
        events::RawChainLog log = makeRawLog(
            100, 2, 5, hexBytes(0xA1, 32), hexBytes(0xB1, 32), publishedTopic(), std::move(data), removed,
            1'700'000'000, 1'700'000'001'000);
        log.topics[1] = addressTopic(author);
        return log;
    }
}

TEST_F(UnitTest, Events_Decoder_PublishedEvent_DecodesCanonicalFields)
{
    events::PTEventDecoder decoder;

    const chain::Address author = makeAddressFromByte(0x22);
    const chain::Address entity = makeAddressFromByte(0x33);
    const auto decoded = decoder.decode(publishedLog(
        author, encodePublishedEventData(pt::EntityKind::TRANSFORMATION, "TransformAlpha", entity, 0xAA)));
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->event_type, events::EventType::TRANSFORMATION_ADDED);
    EXPECT_EQ(decoded->state, events::EventState::OBSERVED);
    EXPECT_EQ(decoded->name, "TransformAlpha");
    // A publication's sender is its author.
    EXPECT_EQ(decoded->author, chain::addressToHex(author));
    EXPECT_EQ(decoded->entity_address, chain::addressToHex(entity));
    ASSERT_TRUE(decoded->entity_kind.has_value());
    EXPECT_EQ(*decoded->entity_kind, pt::EntityKind::TRANSFORMATION);
    EXPECT_EQ(decoded->content_hash.value_or(""), hexBytes(0xAA, 32));

    const auto payload = json::parse(decoded->decoded_json, nullptr, false);
    ASSERT_FALSE(payload.is_discarded());
    EXPECT_EQ(payload.value("name", ""), "TransformAlpha");
    EXPECT_EQ(payload.value("author", ""), chain::addressToHex(author));

    // Each kind has its own type.
    const auto connector = decoder.decode(publishedLog(
        author, encodePublishedEventData(pt::EntityKind::CONNECTOR, "ConnectorAlpha", entity)));
    ASSERT_TRUE(connector.has_value());
    EXPECT_EQ(connector->event_type, events::EventType::CONNECTOR_ADDED);

    // A second indexed topic is not this event's layout, and an unknown kind or a zero entity
    // is no publication.
    events::RawChainLog extra_topic = publishedLog(
        author, encodePublishedEventData(pt::EntityKind::TRANSFORMATION, "TransformAlpha", entity));
    extra_topic.topics[2] = addressTopic(author);
    EXPECT_FALSE(decoder.decode(extra_topic).has_value());
    EXPECT_FALSE(decoder.decode(publishedLog(
        author, encodePublishedEventData(static_cast<pt::EntityKind>(3), "TransformAlpha", entity))).has_value());
    EXPECT_FALSE(decoder.decode(publishedLog(
        author, encodePublishedEventData(pt::EntityKind::TRANSFORMATION, "TransformAlpha", chain::Address{}))).has_value());
}

TEST_F(UnitTest, Events_Decoder_RejectsNamesThisServerCannotRepresent)
{
    events::PTEventDecoder decoder;

    // A name is a Solidity identifier and a file name here; anything else a chain
    // event carries, including bytes that are not UTF-8, is refused without throwing.
    for(const std::string & name : {std::string("has space"), std::string("../escape"), std::string("ÿþ"), std::string(129, 'a')})
    {
        const events::RawChainLog log = publishedLog(
            makeAddressFromByte(0x22), encodePublishedEventData(pt::EntityKind::TRANSFORMATION, name, makeAddressFromByte(0x33)));

        std::optional<events::DecodedEvent> decoded;
        EXPECT_NO_THROW(decoded = decoder.decode(log));
        EXPECT_FALSE(decoded.has_value());
    }
}

TEST_F(UnitTest, Events_Decoder_UnsupportedTopic_ReturnsNullopt)
{
    events::PTEventDecoder decoder;

    events::RawChainLog log = makeRawLog(
        100,
        0,
        0,
        hexBytes(0xA2, 32),
        hexBytes(0xB2, 32),
        topicForEvent("CompletelyUnknown(address,uint256)"),
        "0x00",
        false,
        1'700'000'010,
        1'700'000'011'000);

    const auto decoded = decoder.decode(log);
    EXPECT_FALSE(decoded.has_value());
}

TEST_F(UnitTest, Events_Decoder_MalformedPayload_ReturnsNullopt)
{
    events::PTEventDecoder decoder;

    events::RawChainLog log = makeRawLog(
        100,
        0,
        0,
        hexBytes(0xA3, 32),
        hexBytes(0xB3, 32),
        publishedTopic(),
        "0x1234",
        false,
        1'700'000'020,
        1'700'000'021'000);

    const auto decoded = decoder.decode(log);
    EXPECT_FALSE(decoded.has_value());
}

TEST_F(UnitTest, Events_Decoder_RemovedFlag_MapsToRemovedState)
{
    events::PTEventDecoder decoder;

    const chain::Address author = makeAddressFromByte(0x16);
    const chain::Address entity = makeAddressFromByte(0x17);

    const events::RawChainLog log = publishedLog(
        author, encodePublishedEventData(pt::EntityKind::CONDITION, "ConditionAlpha", entity), true);

    const auto decoded = decoder.decode(log);
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->event_type, events::EventType::CONDITION_ADDED);
    EXPECT_EQ(decoded->state, events::EventState::REMOVED);
}

TEST_F(UnitTest, Events_Decoder_MissingTopic0_ReturnsNullopt)
{
    events::PTEventDecoder decoder;

    events::RawChainLog log{};
    log.chain_id = CHAIN_ID;
    log.block_number = 10;
    log.block_hash = hexBytes(0xAA, 32);
    log.tx_hash = hexBytes(0xBB, 32);
    log.log_index = 1;
    log.tx_index = 1;
    log.address = hexAddress(0x11);
    log.data_hex = "0x";
    log.seen_at_ms = 1'700'000'032'000;

    const auto decoded = decoder.decode(log);
    EXPECT_FALSE(decoded.has_value());
}

TEST_F(UnitTest, Events_ParseRawLog_RejectsLogMissingRequiredFields)
{
    json log_json = json::object();
    log_json["blockNumber"] = "0x10";
    // intentionally omit "blockHash" and other required fields
    log_json["topics"] = json::array();

    const auto parsed = parse::parseRawLog(log_json, 1'700'000'050'000, CHAIN_ID);
    EXPECT_FALSE(parsed.has_value());
}

TEST_F(UnitTest, Events_ParseRawLog_RejectsLogWithMalformedHexQuantity)
{
    json log_json = json::object();
    log_json["blockNumber"] = "0xZZZZ";
    log_json["blockHash"] = hexBytes(0xA0, 32);
    log_json["transactionHash"] = hexBytes(0xB0, 32);
    log_json["transactionIndex"] = "0x0";
    log_json["logIndex"] = "0x0";
    log_json["address"] = hexAddress(0x11);
    log_json["data"] = "0x";
    log_json["topics"] = json::array({hexBytes(0xC0, 32)});

    const auto parsed = parse::parseRawLog(log_json, 1'700'000'051'000, CHAIN_ID);
    EXPECT_FALSE(parsed.has_value());
}

TEST_F(UnitTest, Events_ParseRawLog_AcceptsWellFormedLog)
{
    json log_json = json::object();
    log_json["blockNumber"] = "0x10";
    log_json["blockHash"] = hexBytes(0xA0, 32);
    log_json["transactionHash"] = hexBytes(0xB0, 32);
    log_json["transactionIndex"] = "0x1";
    log_json["logIndex"] = "0x2";
    log_json["address"] = hexAddress(0x11);
    log_json["data"] = "0x";
    log_json["topics"] = json::array({hexBytes(0xC0, 32)});

    const auto parsed = parse::parseRawLog(log_json, 1'700'000'052'000, CHAIN_ID);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->block_number, 0x10);
    EXPECT_EQ(parsed->tx_index, 0x1);
    EXPECT_EQ(parsed->log_index, 0x2);
}
