#include "unit-tests.hpp"

#include "fake_eth_node.hpp"

#include <algorithm>
#include <limits>
#include <string>
#include <vector>

using namespace dcn;
using namespace dcn::tests;
using namespace dcn::tests::fake_eth;

namespace
{
    std::vector<std::uint8_t> bytesOf(const std::string & hex)
    {
        const auto bytes = evmc::from_hex(hex).value();
        return std::vector<std::uint8_t>(bytes.begin(), bytes.end());
    }

    std::vector<std::uint8_t> word(const std::uint64_t value)
    {
        return pt::abi::uintComponent(value).data;
    }
}

TEST_F(UnitTest, Chain_AbiReaders_RefuseOffsetsThatWouldWrapAround)
{
    const std::vector<std::uint8_t> data(64, 0);
    const std::size_t huge = std::numeric_limits<std::size_t>::max() - 8;

    EXPECT_FALSE(chain::readWordAsSizeT(data.data(), data.size(), huge).has_value());
    EXPECT_FALSE(chain::readWordAsSizeT(data.data(), data.size(), 33).has_value());
    EXPECT_TRUE(chain::readWordAsSizeT(data.data(), data.size(), 32).has_value());

    EXPECT_FALSE(chain::decodeAbiString(data.data(), data.size(), huge).has_value());
    EXPECT_FALSE(chain::decodeAbiUint32Array(data.data(), data.size(), huge).has_value());

    // A string array whose element offset points past the buffer.
    std::vector<std::uint8_t> array = word(1);
    const auto distant = word(std::numeric_limits<std::uint64_t>::max() - 16);
    array.insert(array.end(), distant.begin(), distant.end());
    EXPECT_FALSE(chain::decodeAbiStringArray(array.data(), array.size(), 0).has_value());
}

// Runner.genWithPaths returns the values and the path of each scalar in one order, so the
// particles pair them by position.
TEST_F(UnitTest, Pt_DecodeParticles_RoundTripsRunnerOutput)
{
    const auto particles = pt::decodeParticles(bytesOf(encodeGenWithPathsResult(
        {{1, 2, 3}, {}, {4294967295u}},
        {"/Root:0", "/Root:1/Child:0", "/Root:2"})));
    ASSERT_TRUE(particles.has_value());
    ASSERT_EQ(particles->size(), 3u);
    EXPECT_EQ(particles->at(0).path(), "/Root:0");
    EXPECT_EQ(particles->at(0).data_size(), 3);
    EXPECT_EQ(particles->at(0).data(2), 3u);
    EXPECT_EQ(particles->at(1).path(), "/Root:1/Child:0");
    EXPECT_EQ(particles->at(1).data_size(), 0);
    EXPECT_EQ(particles->at(2).data(0), 4294967295u);
}

TEST_F(UnitTest, Pt_ParticlesJson_KeepsTheFullUint32Range)
{
    const auto particles = pt::decodeParticles(bytesOf(encodeGenWithPathsResult(
        {{0u, 2147483647u, 2147483648u, 4294967295u}}, {"/Root:0"})));
    ASSERT_TRUE(particles.has_value());

    const auto body = parse::parseToJson(*particles, parse::use_json);
    ASSERT_TRUE(body.has_value());
    EXPECT_EQ(body->dump(), R"([{"data":[0,2147483647,2147483648,4294967295],"path":"/Root:0"}])");
}

TEST_F(UnitTest, Pt_DecodeParticles_RefusesMalformedRunnerOutputWithoutReadingPastIt)
{
    // 32 bytes, so the path fills its last word and every truncation cuts into it.
    const std::string path = "/" + std::string(29, 'R') + ":0";
    const auto valid = bytesOf(encodeGenWithPathsResult({{1, 2, 3}}, {path}));
    ASSERT_TRUE(pt::decodeParticles(valid).has_value());

    // Every truncation of a valid encoding is refused.
    for(std::size_t size = 0; size < valid.size(); size += 7)
    {
        const std::vector<std::uint8_t> truncated(valid.begin(), valid.begin() + static_cast<std::ptrdiff_t>(size));
        EXPECT_FALSE(pt::decodeParticles(truncated).has_value()) << size;
    }

    // As many paths as scalars, or the pairing is wrong.
    EXPECT_FALSE(pt::decodeParticles(bytesOf(encodeGenWithPathsResult({{1, 2, 3}}, {path, path}))).has_value());
    EXPECT_FALSE(pt::decodeParticles(bytesOf(encodeGenWithPathsResult({{1}, {2}}, {path}))).has_value());

    // The paths, which follow the values in `valid`.
    const auto paths_offset = chain::readWordAsSizeT(valid.data(), valid.size(), 32);
    ASSERT_TRUE(paths_offset.has_value());
    const std::vector<std::uint8_t> paths(valid.begin() + static_cast<std::ptrdiff_t>(*paths_offset), valid.end());
    const auto withValues = [&paths](std::vector<std::uint8_t> values)
    {
        // Heads: the values at 64, the paths right after them.
        std::vector<std::uint8_t> out = word(64);
        const auto head = word(64 + values.size());
        out.insert(out.end(), head.begin(), head.end());
        out.insert(out.end(), values.begin(), values.end());
        out.insert(out.end(), paths.begin(), paths.end());
        return out;
    };
    // A count far larger than the buffer could hold.
    EXPECT_FALSE(pt::decodeParticles(withValues(word(1ull << 40))).has_value());

    // An element offset pointing outside the buffer.
    std::vector<std::uint8_t> bad_element = word(1);
    const auto distant = word(std::numeric_limits<std::uint64_t>::max() - 64);
    bad_element.insert(bad_element.end(), distant.begin(), distant.end());
    EXPECT_FALSE(pt::decodeParticles(withValues(bad_element)).has_value());

    // A value that does not fit the uint32 the runner returns: the last value word of the
    // values, which end where the paths begin.
    auto oversized = valid;
    oversized[*paths_offset - 5] = 0x01;
    EXPECT_FALSE(pt::decodeParticles(oversized).has_value());
}

TEST_F(UnitTest, Chain_ReadUint64Word_RejectsOverflowAndShortInput)
{
    std::vector<std::uint8_t> word(32, 0);
    word[31] = 0x2A;
    EXPECT_EQ(chain::readUint64Word(word), std::optional<std::uint64_t>(42));

    std::fill(word.begin() + 24, word.end(), 0xFF);
    EXPECT_EQ(chain::readUint64Word(word), std::optional<std::uint64_t>(std::numeric_limits<std::uint64_t>::max()));

    word[23] = 0x01;
    EXPECT_FALSE(chain::readUint64Word(word).has_value());

    EXPECT_FALSE(chain::readUint64Word(std::vector<std::uint8_t>(31, 0)).has_value());
    EXPECT_FALSE(chain::readUint64Word(std::vector<std::uint8_t>(32, 0), 1).has_value());
    EXPECT_FALSE(chain::readUint64Word(word.data(), word.size(), std::numeric_limits<std::size_t>::max() - 8).has_value());
}

TEST_F(UnitTest, Chain_ReadAddressWord_RejectsWrappingOffset)
{
    const std::vector<std::uint8_t> word(32, 0);
    EXPECT_TRUE(chain::readAddressWord(word).has_value());
    EXPECT_FALSE(chain::readAddressWord(word.data(), word.size(), std::numeric_limits<std::size_t>::max() - 8).has_value());
}

TEST_F(UnitTest, Chain_ToHexQuantity_EncodesSignedAndUnsigned)
{
    EXPECT_EQ(chain::toHexQuantity(0), "0x0");
    EXPECT_EQ(chain::toHexQuantity(std::int64_t{-5}), "0x0");
    EXPECT_EQ(chain::toHexQuantity(std::int64_t{255}), "0xff");
    EXPECT_EQ(chain::toHexQuantity(std::numeric_limits<std::uint64_t>::max()), "0xffffffffffffffff");
}

TEST_F(UnitTest, Chain_IsBytes32Hex_RequiresExactly32Bytes)
{
    const std::string hash(64, 'a');
    EXPECT_TRUE(chain::isBytes32Hex(hash));
    EXPECT_TRUE(chain::isBytes32Hex("0x" + hash));
    EXPECT_FALSE(chain::isBytes32Hex("0x" + hash.substr(2)));
    EXPECT_FALSE(chain::isBytes32Hex("0x" + std::string(63, 'a') + "g"));
}

TEST_F(UnitTest, Chain_KeccakBytes_SpanMatchesPointerForm)
{
    const std::vector<std::uint8_t> bytes{1, 2, 3};
    EXPECT_EQ(chain::keccakBytes(bytes), chain::keccakBytes(bytes.data(), bytes.size()));
}
