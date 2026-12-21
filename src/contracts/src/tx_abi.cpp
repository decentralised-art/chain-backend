#include "address.hpp"
#include "tx_internal.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <memory>
#include <openssl/bn.h>

namespace dcn::contracts
{
namespace
{
using std::string;
using std::string_view;
using Big = std::unique_ptr<BIGNUM, decltype(&BN_free)>;
constexpr size_t limit = tx::maxBytes * 2;
constexpr string_view digits = "0123456789abcdefABCDEF";

Big parseNumber(const string& s, bool hex = false)
{
    check(!s.empty() && s.size() <= (hex ? 64 : 78) && s.find_first_not_of(hex ? digits : "0123456789") == string::npos,
          "Invalid integer");
    BIGNUM* p = nullptr;
    int n = hex ? BN_hex2bn(&p, s.c_str()) : BN_dec2bn(&p, s.c_str());
    Big value(p, BN_free);
    check(n == static_cast<int>(s.size()) && BN_num_bits(p) <= 256, "Integer outside uint256");
    return value;
}

string render(const Big& b, bool hex = false)
{
    char* p = hex ? BN_bn2hex(b.get()) : BN_bn2dec(b.get());
    if (!p) throw std::bad_alloc();
    string result(p);
    OPENSSL_free(p);
    if (!hex) return result;
    if (result.size() > 1 && result.front() == '0') result.erase(0, 1);
    return lower(result);
}

string leftPad(string s)
{
    check(s.size() <= 64, "ABI word too wide");
    return string(64 - s.size(), '0') + s;
}

string offsetWord(size_t size) { return leftPad(quantity(size).substr(2)); }

string integerWord(const J& input, bool isSigned, int width)
{
    string s;
    if (input.is_string())
        s = input.get<string>();
    else
    {
        check(input.is_number() && std::abs(input.get<double>()) <= 9007199254740991. &&
                  std::trunc(input.get<double>()) == input.get<double>(),
              "Use decimal strings for large integers");
        s = std::to_string(input.get<int64_t>());
    }
    bool negative = s.starts_with('-');
    if (negative) s.erase(0, 1);
    bool hex = s.starts_with("0x");
    auto n = parseNumber(hex ? s.substr(2) : s, hex);
    negative = negative && !BN_is_zero(n.get());
    if (negative)
    {
        auto bound = parseNumber("0");
        check(isSigned && BN_set_bit(bound.get(), width - 1) && BN_cmp(n.get(), bound.get()) <= 0,
              "Negative integer outside type");
        check(BN_set_word(bound.get(), 0) && BN_set_bit(bound.get(), 256) && BN_sub(n.get(), bound.get(), n.get()),
              "ABI integer overflow");
    }
    else
        check(BN_num_bits(n.get()) <= width - isSigned, "Integer outside type");
    return leftPad(render(n, true));
}

bool identifier(string_view name)
{
    return !name.empty() && !std::isdigit(static_cast<unsigned char>(name.front())) &&
           name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_$0123456789") ==
               string_view::npos;
}

int lengthOf(string_view raw, int max)
{
    int n = 0;
    auto [p, ec] = std::from_chars(raw.data(), raw.data() + raw.size(), n);
    check(ec == std::errc {} && p == raw.data() + raw.size() && n > 0 && n <= max && raw[0] != '0',
          "Invalid ABI type length");
    return n;
}

// Width is in hexadecimal characters. Dynamic values occupy a single
// offset in their parent's head, relative to the start of that head.
struct Type
{
    string name, kind, canonical;
    std::vector<Type> members;
    int size = 0;
    bool dynamic = false;
    size_t width = 64;
};

Type parseType(const J& param, unsigned depth);

Type tuple(const J& params, unsigned depth = 0)
{
    check(params.is_array() && params.size() <= 4096 && depth <= 32, "Invalid ABI parameters");
    Type result;
    result.kind = "tuple";
    result.canonical = "(";
    result.width = 0;
    for (const auto& p : params)
    {
        auto& field = result.members.emplace_back(parseType(p, depth + 1));
        if (result.members.size() != 1) result.canonical += ",";
        result.canonical += field.canonical;
        result.dynamic |= field.dynamic;
        result.width += field.width;
        check(result.width <= limit, "ABI tuple too large");
    }
    result.canonical += ")";
    if (result.dynamic) result.width = 64;
    return result;
}

Type parseType(const J& param, unsigned depth)
{
    check(depth <= 32 && param.is_object() && param.contains("type"), "Invalid ABI parameter");
    string s = param.at("type");
    check(s.size() <= 512, "Invalid ABI type");
    auto i = s.find('[');
    Type type;
    type.kind = type.canonical = s.substr(0, i);
    const auto kind = type.kind;
    if (kind == "tuple")
        type = tuple(param.at("components"), depth);
    else if (kind == "bytes" || kind == "string")
        type.dynamic = true;
    else if (kind.starts_with("bytes"))
    {
        type.kind = "bytesN";
        type.size = lengthOf(kind.substr(5), 32);
    }
    else if (kind.starts_with("int") || kind.starts_with("uint"))
    {
        type.kind = kind.starts_with("uint") ? "uint" : "int";
        string bits = kind.substr(type.kind.size());
        type.size = bits.empty() ? 256 : lengthOf(bits, 256);
        check(type.size % 8 == 0, "Invalid integer type");
        type.canonical = type.kind + std::to_string(type.size);
    }
    else
        check(kind == "bool" || kind == "address", "Unsupported ABI type");
    while (i != string::npos)
    {
        auto j = s.find(']', i);
        check(++depth <= 32 && s[i] == '[' && j != string::npos, "Invalid ABI array");
        Type array;
        array.kind = "array";
        array.size = j == i + 1 ? 0 : lengthOf(s.substr(i + 1, j - i - 1), 4096);
        array.canonical = type.canonical + s.substr(i, j - i + 1);
        array.dynamic = !array.size || type.dynamic;
        if (!array.dynamic) array.width = type.width * array.size;
        check(array.width <= limit, "ABI array too large");
        array.members.push_back(std::move(type));
        type = std::move(array);
        i = j + 1 == s.size() ? string::npos : j + 1;
    }
    type.name = param.value("name", "");
    check(type.name.empty() || identifier(type.name), "Invalid ABI parameter name");
    return type;
}

string encode(const Type& type, const J& v)
{
    const auto& kind = type.kind;
    if (kind == "tuple" || kind == "array")
    {
        const bool array = kind == "array";
        const size_t count = array ? (type.size ? size_t(type.size) : v.size()) : type.members.size();
        check((v.is_array() || (!array && v.is_object())) && count == v.size() && count <= 4096,
              "Invalid ABI tuple or array");
        auto field = [&](size_t i) -> const Type& { return type.members[array ? 0 : i]; };
        size_t width = 0;
        for (size_t i = 0; i < count; ++i)
            width += field(i).width;
        check(width <= limit, "ABI array too large");
        string head, tail;
        std::set<string> names;
        for (size_t i = 0; i < count; ++i)
        {
            const auto& f = field(i);
            if (v.is_object()) check(!f.name.empty() && names.insert(f.name).second, "Invalid tuple names");
            auto data = encode(f, v.is_array() ? v.at(i) : v.at(f.name));
            if (f.dynamic)
            {
                head += offsetWord((width + tail.size()) / 2);
                tail += data;
            }
            else
                head += data;
            check(head.size() + tail.size() <= limit, "ABI payload too large", 413);
        }
        return (array && !type.size ? offsetWord(count) : "") + head + tail;
    }
    if (kind == "address") return leftPad(address(v.get<string>()).substr(2));
    if (kind == "bool")
    {
        check(v.is_boolean(), "Expected bool");
        return offsetWord(v.get<bool>());
    }
    if (kind == "int" || kind == "uint") return integerWord(v, kind == "int", type.size);
    string data = kind == "string" ? tx::hex(v.get_ref<const string&>()) : tx::bytes(v, tx::maxBytes, true).substr(2);
    check(data.size() <= limit, "ABI payload too large", 413);
    if (kind == "bytesN") check(data.size() == size_t(type.size) * 2, "Wrong bytes length");
    const auto length = data.size() / 2;
    data.resize((data.size() + 63) / 64 * 64, '0');
    return (kind == "bytesN" ? "" : offsetWord(length)) + data;
}

string_view take(string_view& raw, size_t count = 64)
{
    check(raw.size() >= count, "Truncated ABI data");
    auto value = raw.substr(0, count);
    raw.remove_prefix(count);
    return value;
}

size_t readLength(string_view& raw)
{
    auto word = take(raw);
    size_t n = 0;
    auto [p, ec] = std::from_chars(word.data(), word.data() + word.size(), n, 16);
    check(ec == std::errc {} && p == word.data() + word.size() && n <= tx::maxBytes, "ABI offset out of range");
    return n;
}

J decode(const Type& t, string_view& raw, size_t& budget)
{
    check(budget > 0, "Too many ABI values");
    --budget;
    const auto& k = t.kind;
    if (k == "array" || k == "tuple")
    {
        bool array = k == "array";
        size_t count = array ? (t.size ? size_t(t.size) : readLength(raw)) : t.members.size();
        check(count <= 4096 && count <= budget, "Invalid ABI length");
        auto field = [&](size_t i) -> const Type& { return t.members[array ? 0 : i]; };
        size_t width = 0;
        for (size_t i = 0; i < count; ++i)
            width += field(i).width;
        size_t before = raw.size();
        auto head = take(raw, width);
        J values = J::array();
        for (size_t i = 0; i < count; ++i)
        {
            const auto& f = field(i);
            if (f.dynamic) check(readLength(head) * 2 == before - raw.size(), "Invalid ABI offset");
            values.push_back(decode(f, f.dynamic ? raw : head, budget));
        }
        return values;
    }
    if (k == "string" || k == "bytes")
    {
        size_t n = readLength(raw) * 2;
        auto data = take(raw, n);
        check(take(raw, (64 - n % 64) % 64).find_first_not_of('0') == string_view::npos, "Invalid ABI padding");
        if (k == "bytes") return "0x" + string(data);
        J result = tx::unhex(data);
        (void)result.dump(); // Validate the ABI string as UTF-8 before responding.
        return result;
    }
    auto word = take(raw);
    if (k == "address")
    {
        check(word.substr(0, 24).find_first_not_of('0') == string_view::npos, "Invalid ABI address");
        return chain::addressToChecksumHex(chain::addressFromHex(word.substr(24)).value());
    }
    if (k == "bool")
    {
        check(word == offsetWord(0) || word == offsetWord(1), "Invalid ABI bool");
        return word.back() == '1';
    }
    if (k == "bytesN")
    {
        check(word.substr(t.size * 2).find_first_not_of('0') == string_view::npos, "Invalid ABI bytes");
        return "0x" + string(word.substr(0, t.size * 2));
    }
    auto n = parseNumber(string(word), true);
    if (k == "int" && BN_is_bit_set(n.get(), 255))
    {
        auto bound = parseNumber("0");
        check(BN_set_bit(bound.get(), 256) && BN_sub(n.get(), n.get(), bound.get()), "ABI integer overflow");
    }
    string decimal = render(n);
    check(integerWord(decimal, k == "int", t.size) == word, "Invalid ABI integer");
    return decimal;
}
} // namespace

namespace tx
{
string bytes(const J& value, size_t max, bool allowEmpty)
{
    check(value.is_string(), "Expected hex bytes");
    const auto& s = value.get_ref<const string&>();
    if (s.size() > 2 + max * 2) fail(413, "Byte length exceeds limit", "too_large");
    check(s.starts_with("0x") && (allowEmpty || s.size() > 2) && s.size() % 2 == 0 &&
              s.find_first_not_of(digits, 2) == string::npos,
          "Invalid hex bytes");
    return lower(s);
}

string hex(string_view data)
{
    string out;
    out.reserve(data.size() * 2);
    for (unsigned char ch : data)
    {
        out += digits[ch >> 4];
        out += digits[ch & 15];
    }
    return out;
}

string unhex(string_view data)
{
    check(data.size() % 2 == 0, "Odd hex length");
    string out;
    out.reserve(data.size() / 2);
    while (!data.empty())
    {
        unsigned int n;
        auto [p, ec] = std::from_chars(data.data(), data.data() + 2, n, 16);
        check(ec == std::errc {} && p == data.data() + 2, "Invalid hex");
        out += static_cast<char>(n);
        data.remove_prefix(2);
    }
    return out;
}

string bumped(const string& price)
{
    auto n = parseNumber(price);
    check(BN_mul_word(n.get(), 5) && BN_rshift(n.get(), n.get(), 2) && BN_add_word(n.get(), 1) &&
              BN_num_bits(n.get()) <= 256,
          "Fee overflow");
    return render(n);
}
} // namespace tx

string uintQuantity(const string& decimal)
{
    check(decimal == "0" || !decimal.starts_with('0'), "Noncanonical decimal");
    return "0x" + render(parseNumber(decimal), true);
}

string uintDecimal(const string& hex)
{
    check(hex.starts_with("0x"), "Expected RPC quantity");
    return render(parseNumber(hex.substr(2), true));
}

string uintAddMul(const string& a, const string& b, const string& c)
{
    auto x = parseNumber(a), y = parseNumber(b), z = parseNumber(c);
    std::unique_ptr<BN_CTX, decltype(&BN_CTX_free)> ctx(BN_CTX_new(), BN_CTX_free);
    check(ctx && BN_mul(y.get(), y.get(), z.get(), ctx.get()) && BN_add(x.get(), x.get(), y.get()) &&
              BN_num_bits(x.get()) <= 256,
          "Fee overflow");
    return render(x);
}

string abiSignature(const J& fragment)
{
    return fragment.at("name").get<string>() + tuple(fragment.value("inputs", J::array())).canonical;
}

string abiSelector(const J& fragment)
{
    return hashHex("0x" + tx::hex(abiSignature(fragment))).substr(0, fragment.at("type") == "event" ? 66 : 10);
}

void validateAbi(const J& abi)
{
    check(abi.is_array() && abi.size() <= 2048, "Expected ABI array");
    try
    {
        bool constructor = false;
        for (const auto& item : abi)
        {
            string type = item.at("type");
            if (type == "constructor")
            {
                check(!constructor, "Duplicate constructor");
                constructor = true;
            }
            else if (type == "function" || type == "event" || type == "error")
            {
                const string name = item.at("name");
                check(identifier(name), "Invalid ABI name");
            }
            else
                check(type == "fallback" || type == "receive", "Invalid ABI fragment");
            if (item.contains("stateMutability"))
            {
                const auto& m = item.at("stateMutability");
                check(m == "payable" || m == "nonpayable" || m == "view" || m == "pure", "Invalid mutability");
            }
            if (item.contains("payable")) check(item.at("payable").is_boolean(), "Invalid payable");
            if (item.contains("constant")) check(item.at("constant").is_boolean(), "Invalid constant");
            for (const string field : {"inputs", "outputs"})
            {
                if (!item.contains(field)) continue;
                const auto& params = item.at(field);
                tuple(params);
                for (const auto& p : params)
                    if (p.contains("indexed"))
                        check(type == "event" && field == "inputs" && p.at("indexed").is_boolean(),
                              "Invalid indexed parameter");
            }
        }
    }
    catch (const std::exception&)
    {
        fail(400, "Invalid Solidity ABI", "invalid_abi");
    }
}

J abiEncode(const J& abi, const string& method, const J& args, bool hasValue, bool deploy)
{
    validateAbi(abi);
    check(args.is_array(), "Expected argument array");
    try
    {
        J fragment = nullptr;
        check(deploy || (!method.empty() && method.size() <= 2048), "Invalid method");
        for (const auto& f : abi)
        {
            if (deploy ? f.at("type") == "constructor"
                       : (f.at("type") == "function" && (f.at("name") == method || abiSignature(f) == method)))
            {
                check(fragment.is_null(), "Ambiguous function");
                fragment = f;
            }
        }
        if (deploy && fragment.is_null()) fragment = {{"type", "constructor"}};
        check(!fragment.is_null(), "Missing method");
        check(!hasValue || (fragment.contains("stateMutability")
                                ? fragment.at("stateMutability") == "payable"
                                : (!fragment.value("constant", false) && fragment.value("payable", !deploy))),
              "Non-payable method");
        string data =
            (deploy ? "0x" : abiSelector(fragment)) + encode(tuple(fragment.value("inputs", J::array())), args);
        check(data.size() <= limit + 2, "ABI payload too large", 413);
        return {{"data", data}, {"fragment", fragment}};
    }
    catch (const Error& e)
    {
        if (e.status == 413) fail(413, "ABI payload exceeds limit", "too_large");
    }
    catch (const J::exception&)
    {
    }
    fail(400, "Check full method signature, ABI, typed arguments and payable value", "invalid_arguments");
}

J abiDecode(const J& params, const string& raw)
{
    try
    {
        string data = tx::bytes(raw, tx::maxBytes, true);
        string_view remaining(data);
        remaining.remove_prefix(2);
        size_t budget = 65536;
        J result = decode(tuple(params), remaining, budget);
        check(remaining.empty(), "Trailing ABI data");
        return result;
    }
    catch (const std::exception&)
    {
        fail(422, "Return data did not match the ABI", "abi_mismatch");
    }
}

J abiEvent(const J& fragment, const J& topics, const string& raw)
{
    const J inputs = fragment.value("inputs", J::array());
    J unindexed = J::array(), values = J::array();
    size_t i = fragment.value("anonymous", false) ? 0 : 1, j = 0;
    check(topics.is_array() && (!i || (!topics.empty() && topics.at(0) == abiSelector(fragment))), "Wrong event");
    for (const auto& input : inputs)
        if (!input.value("indexed", false)) unindexed.push_back(input);
    auto fields = abiDecode(unindexed, raw);
    for (const auto& input : inputs)
    {
        if (!input.value("indexed", false))
            values.push_back(fields.at(j++));
        else
        {
            auto type = parseType(input, 1);
            auto topic = tx::bytes(topics.at(i++), 32);
            check(topic.size() == 66, "Invalid event topic");
            if (type.dynamic || type.kind == "tuple" || type.kind == "array")
                values.push_back(topic);
            else
                values.push_back(abiDecode(J::array({input}), topic).at(0));
        }
    }
    check(topics.size() == i, "Unexpected event topic");
    return values;
}
} // namespace dcn::contracts
