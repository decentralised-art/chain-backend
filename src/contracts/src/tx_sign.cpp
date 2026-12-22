#include "eth_tx.hpp"
#include "format_hash.hpp"
#include "hex.hpp"
#include "publication.hpp"
#include "tx_internal.hpp"

#include <algorithm>

namespace dcn::contracts
{
namespace
{
namespace rlp = dcn::publish::rlp;
using std::string;
using Bytes = std::vector<uint8_t>;

Bytes encodeBytes(const string& s)
{
    const auto data = evmc::from_hex(s);
    check(data.has_value(), "Expected bytes");
    return rlp::encodeBytes(*data);
}

Bytes encodeQuantity(const string& decimal)
{
    string s = uintQuantity(decimal).substr(2);
    if (s == "0") return rlp::encodeBytes({});
    if (s.size() % 2) s.insert(0, "0");
    return encodeBytes(s);
}

void requireCanonical(bool valid)
{
    if (!valid) fail(400, "Expected a signed transaction in canonical encoding", "bad_transaction");
}

// Only the signature follows the prepared fields. Its two integers
// are short RLP byte strings of at most 32 bytes each.
Bytes readScalar(std::span<const uint8_t>& tail, uint8_t* word)
{
    requireCanonical(!tail.empty());
    const auto prefix = tail.front();
    size_t length = 1;
    if (prefix >= 128)
    {
        requireCanonical(prefix > 128 && prefix <= 160);
        length = prefix - 128;
        tail = tail.subspan(1);
    }
    requireCanonical(tail.size() >= length && tail.front() != 0);
    const auto n = tail.first(length);
    std::ranges::copy(n, word + 32 - length);
    tail = tail.subspan(length);
    return rlp::encodeBytes(n);
}
} // namespace

string createAddress(const string& from, uint64_t nonce)
{
    const std::array fields = {encodeBytes(address(from)), rlp::encodeUint(nonce)};
    return "0x" + chain::bytes32ToHex(chain::keccakBytes(rlp::encodeList(fields))).substr(26);
}

string tx::verifySigned(const J& expected, const string& raw)
{
    const auto packet = evmc::from_hex(raw);
    requireCanonical(packet && packet->size() >= 5 && packet->at(0) == 2 && packet->at(1) >= 0xc0);
    std::vector<Bytes> fields {rlp::encodeUint(expected.at("chain_id")),
                               rlp::encodeUint(expected.at("nonce")),
                               encodeQuantity(expected.at("max_priority_fee_per_gas")),
                               encodeQuantity(expected.at("max_fee_per_gas")),
                               encodeQuantity(expected.at("gas_limit")),
                               expected.at("to").is_null() ? rlp::encodeBytes({}) : encodeBytes(expected.at("to")),
                               encodeQuantity(expected.at("value")),
                               encodeBytes(expected.at("data")),
                               rlp::encodeList({})};
    Bytes signing = rlp::encodeList(fields);
    signing.insert(signing.begin(), 2);

    // Every payload byte, including all 256-bit amounts and the empty
    // access list, must match the lease before considering the signature.
    auto data = std::span<const uint8_t>(*packet);
    const size_t start = 2 + std::max(0, int(data[1]) - 0xf7);
    requireCanonical(data.size() >= start);
    data = data.subspan(start);
    for (const auto& field : fields)
    {
        if (data.size() < field.size() || !std::ranges::equal(data.first(field.size()), field))
            fail(409, "Transaction fields differ from the prepared intent", "transaction_mismatch");
        data = data.subspan(field.size());
    }
    requireCanonical(!data.empty() && (data.front() == 0x80 || data.front() == 1));
    std::array<uint8_t, 65> sig {};
    sig[64] = data.front() == 1;
    data = data.subspan(1);
    fields.push_back(rlp::encodeUint(sig[64]));
    fields.push_back(readScalar(data, sig.data()));
    fields.push_back(readScalar(data, sig.data() + 32));
    requireCanonical(data.empty() &&
                     std::ranges::equal(rlp::encodeList(fields), std::span<const uint8_t>(*packet).subspan(1)));

    auto sender = pt::recoverSigner(chain::keccakBytes(signing), sig);
    requireCanonical(sender.has_value());
    if (chain::addressToHex(*sender) != expected.at("from").get<string>())
        fail(409, "Signer differs from prepared intent", "transaction_mismatch");
    return chain::bytes32ToHex(chain::keccakBytes(*packet));
}
} // namespace dcn::contracts
