#include "common.hpp"

#include "address.hpp"
#include "hex.hpp"
#include "keccak256.hpp"

#include <algorithm>
#include <charconv>
#include <memory>
#include <openssl/evp.h>

namespace dcn::contracts
{
thread_local int traceBudgetMiB = 32;
[[noreturn]] void fail(int status, const std::string& msg, const std::string& code) { throw Error(status, msg, code); }
void check(bool b, const std::string& msg, int status)
{
    if (!b) fail(status, msg);
}
void fields(const J& input, std::initializer_list<std::string> allowed)
{
    check(input.is_object(), "Expected object");
    for (auto const& [k, v] : input.items())
        check(std::ranges::find(allowed, k) != allowed.end(), "Unknown field: " + k.substr(0, 100));
}
std::string lower(std::string s)
{
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return s;
}
std::string address(const std::string& s)
{
    const auto a = chain::addressFromHex(s);
    if (!a || !s.starts_with("0x") ||
        (s.find_first_of("abcdef") != s.npos && s.find_first_of("ABCDEF") != s.npos &&
         chain::addressToChecksumHex(*a) != s))
        fail(400, "Expected a 20-byte Ethereum address", "invalid_address");
    return lower(s);
}
std::string quantity(uint64_t n) { return chain::toHexQuantity(n); }
uint64_t number(const J& val)
{
    if (val.is_string())
    {
        const auto& s = val.get_ref<const std::string&>();
        if (s.starts_with("0x") || s.starts_with("0X"))
        {
            uint64_t n = 0;
            auto [p, ec] = std::from_chars(s.data() + 2, s.data() + s.size(), n, 16);
            if (ec == std::errc {} && p == s.data() + s.size() && n <= 9007199254740991ULL) return n;
        }
    }
    fail(502, "Invalid integer from node", "bad_rpc_data");
}
std::string hashHex(const std::string& hex)
{
    check(hex.starts_with("0x") && hex.size() % 2 == 0, "Invalid hex");
    std::vector<uint8_t> data;
    data.reserve(hex.size() / 2);
    for (size_t i = 2; i < hex.size(); i += 2)
    {
        uint8_t x = 0;
        auto [p, ec] = std::from_chars(hex.data() + i, hex.data() + i + 2, x, 16);
        check(ec == std::errc {} && p == hex.data() + i + 2, "Invalid hex");
        data.push_back(x);
    }
    uint8_t out[32];
    crypto::Keccak256::getHash(data.empty() ? reinterpret_cast<const uint8_t*>("") : data.data(), data.size(), out);
    return chain::bytesToHex(out);
}
std::string base64url(const std::string& s)
{
    check(s.size() <= (1 << 24), "Input too long");
    std::string out(4 * ((s.size() + 2) / 3) + 1, '\0');
    out.resize(EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()),
                               reinterpret_cast<const unsigned char*>(s.data()),
                               static_cast<int>(s.size())));
    while (out.ends_with('='))
        out.pop_back();
    std::ranges::replace(out, '+', '-');
    std::ranges::replace(out, '/', '_');
    return out;
}
std::string unbase64url(const std::string& s)
{
    check(s.size() <= (1 << 24) && s.size() % 4 != 1, "Invalid cursor");
    std::string input = s;
    std::ranges::replace(input, '-', '+');
    std::ranges::replace(input, '_', '/');
    while (input.size() % 4)
        input += '=';
    std::string out(input.size() + 1, '\0');
    int len = EVP_DecodeBlock(reinterpret_cast<unsigned char*>(out.data()),
                              reinterpret_cast<const unsigned char*>(input.data()),
                              static_cast<int>(input.size()));
    check(len >= static_cast<int>(input.size() - s.size()), "Invalid cursor");
    out.resize(len - (input.size() - s.size()));
    check(base64url(out) == s, "Invalid cursor");
    return out;
}
namespace
{
void requireSQL(sqlite3* db, int rc)
{
    if (rc == SQLITE_OK) return;
    if ((rc & 255) == SQLITE_BUSY || (rc & 255) == SQLITE_LOCKED) fail(503, "Database is busy", "busy");
    if ((rc & 255) == SQLITE_CONSTRAINT) fail(409, "Record conflicts with stored state", "conflict");
    throw std::runtime_error(sqlite3_errmsg(db));
}
} // namespace
J rows(sqlite3* db, const std::string& stmt, const J& params)
{
    sqlite3_stmt* raw = nullptr;
    auto rc = sqlite3_prepare_v2(db, stmt.c_str(), -1, &raw, nullptr);
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> st(raw, sqlite3_finalize);
    requireSQL(db, rc);
    if (!raw || params.size() != static_cast<size_t>(sqlite3_bind_parameter_count(raw)))
        throw std::logic_error("Invalid SQL binding count");
    int i = 0;
    for (const J& p : params)
    {
        ++i;
        if (p.is_null())
            rc = sqlite3_bind_null(raw, i);
        else if (p.is_boolean())
            rc = sqlite3_bind_int(raw, i, p.get<bool>());
        else if (p.is_number_integer())
            rc = sqlite3_bind_int64(raw, i, p.get<int64_t>());
        else if (p.is_number())
            rc = sqlite3_bind_double(raw, i, p.get<double>());
        else
        {
            const std::string v = p.is_string() ? p.get<std::string>() : p.dump();
            rc = sqlite3_bind_text(raw, i, v.data(), static_cast<int>(v.size()), SQLITE_TRANSIENT);
        }
        requireSQL(db, rc);
    }
    J result = J::array();
    while ((rc = sqlite3_step(raw)) == SQLITE_ROW)
    {
        J obj = J::object();
        for (int j = 0; j < sqlite3_column_count(raw); ++j)
        {
            auto& v = obj[sqlite3_column_name(raw, j)];
            switch (sqlite3_column_type(raw, j))
            {
                case SQLITE_INTEGER: v = sqlite3_column_int64(raw, j); break;
                case SQLITE_FLOAT: v = sqlite3_column_double(raw, j); break;
                case SQLITE_NULL: v = nullptr; break;
                default:
                {
                    auto ptr = sqlite3_column_text(raw, j);
                    if (!ptr) throw std::bad_alloc();
                    v = std::string(reinterpret_cast<const char*>(ptr), sqlite3_column_bytes(raw, j));
                }
            }
        }
        result.push_back(std::move(obj));
    }
    if (rc != SQLITE_DONE) requireSQL(db, rc);
    return result;
}
J row(sqlite3* db, const std::string& stmt, const J& params)
{
    J r = rows(db, stmt, params);
    if (r.empty()) return nullptr;
    return std::move(r.front());
}
void sql(sqlite3* db, const std::string& stmt, const J& params)
{
    if (params.empty())
        requireSQL(db, sqlite3_exec(db, stmt.c_str(), nullptr, nullptr, nullptr));
    else
        rows(db, stmt, params);
}
void atomic(sqlite3* db, const std::function<void()>& fn)
{
    const bool outer = sqlite3_get_autocommit(db);
    sql(db, outer ? "BEGIN IMMEDIATE" : "SAVEPOINT dcn_write");
    try
    {
        fn();
        sql(db, outer ? "COMMIT" : "RELEASE dcn_write");
    }
    catch (...)
    {
        sqlite3_exec(db, outer ? "ROLLBACK" : "ROLLBACK TO dcn_write; RELEASE dcn_write", nullptr, nullptr, nullptr);
        throw;
    }
}
J header(const Rpc& rpc, const J& tag)
{
    auto h = rpc("eth_getBlockByNumber",
                 J::array({tag.is_number_integer() ? J(quantity(tag.get<uint64_t>())) : tag, false}));
    if (!h.is_object() || !h.contains("hash") || !h["hash"].is_string() || !chain::isBytes32Hex(h["hash"]) ||
        h["hash"].get_ref<const std::string&>().size() != 66 || !h.contains("number") ||
        (tag.is_number_integer() && number(h["number"]) != tag))
        fail(502, "Requested block is not available", "block_unavailable");
    J out = {
        {"number", number(h["number"])}, {"hash", lower(h["hash"])}, {"parentHash", lower(h.value("parentHash", ""))}};
    if (h.contains("baseFeePerGas")) out["baseFeePerGas"] = h["baseFeePerGas"];
    return out;
}
J pinned(const Rpc& rpc, const std::string& method, J args, const J& block)
{
    args.push_back({{"blockHash", block.at("hash")}, {"requireCanonical", true}});
    try
    {
        return rpc(method, args);
    }
    catch (const Error& e)
    {
        const auto msg = lower(e.what());
        if (e.rpcCode != -32602 && e.rpcCode != -32600 && !msg.contains("blockhash") &&
            !msg.contains("block hash parameter") && !msg.contains("eip-1898"))
            throw;
    }
    args.back() = quantity(block.at("number"));
    J value = rpc(method, args);
    if (header(rpc, block.at("number"))["hash"] != block.at("hash")) fail(409, "Block changed during read", "reorg");
    return value;
}
bool compatibleHeadHeights(const Context& c, uint64_t primary, uint64_t control)
{
    // With no confirmation depth both nodes must agree on the live head itself.
    const uint64_t allowance = c.confirmations > 0 ? 1 : 0;
    return std::max(primary, control) - std::min(primary, control) <= allowance;
}

J tip(Context& c, uint64_t* commonHeight)
{
    const auto latest = header(c.rpc, "latest");
    auto common = latest.at("number").get<uint64_t>();
    J other;
    if (c.reference)
    {
        other = header(c.reference, "latest");
        const auto control = other.at("number").get<uint64_t>();
        if (!compatibleHeadHeights(c, common, control))
            fail(503, "Provider heads exceed the permitted distance", "provider_disagreement");
        common = std::min(common, control);
    }
    const auto height = common - std::min(common, static_cast<uint64_t>(c.confirmations));
    auto confirmed = c.confirmations ? header(c.rpc, height) : latest;
    if (c.reference && (c.confirmations ? header(c.reference, height) : other).at("hash") != confirmed.at("hash"))
        fail(503, "Nodes disagree about the confirmed chain", "provider_disagreement");
    if (commonHeight) *commonHeight = common;
    return confirmed;
}
} // namespace dcn::contracts
