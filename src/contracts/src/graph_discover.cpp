#include "graph_internal.hpp"
#include "history.hpp"
#include "quality.hpp"
#include "tx.hpp"

#include <charconv>
#include <map>
#include <string_view>

namespace dcn::contracts
{
namespace graph_detail
{
std::string addressWord(const J& raw)
{
    if (!hashValid(raw)) return {};
    const auto& text = raw.get_ref<const std::string&>();
    if (!text.starts_with("0x000000000000000000000000")) return {};
    return "0x" + lower(text.substr(26));
}
} // namespace graph_detail

namespace
{
using namespace graph_detail;

constexpr auto implementationSlot = "0x360894a13ba1a3210667c828492db98dca3e2076cc3735a920a3ca505d382bbc";
constexpr auto beaconSlot = "0xa3f0ad74e5423aebfd80d3ef4346578335a9a72aeaee59ff6cb3582b35133d50";
constexpr auto implementationSelector = "0x5c60da1b";

bool validRuntime(const J& value)
{
    if (!value.is_string()) return false;
    const auto& code = value.get_ref<const std::string&>();
    return code.size() > 2 && code.size() <= 2 + 2 * 131072 && code.size() % 2 == 0 && code.starts_with("0x") &&
           code.find_first_not_of("0123456789abcdefABCDEF", 2) == std::string::npos;
}

std::string cloneTarget(const std::string& code)
{
    if (code.size() == 92 && code.starts_with("0x363d3d373d3d3d363d73") &&
        code.ends_with("5af43d82803e903d91602b57fd5bf3"))
        return "0x" + code.substr(22, 40);
    return {};
}

// Only recognize complete Solidity CBOR trailers immediately following INVALID.
std::string_view stripMetadata(std::string_view hex)
{
    if (hex.size() >= 108 && hex.substr(hex.size() - 108).starts_with("fea2646970667358221220") &&
        hex.substr(hex.size() - 22).starts_with("64736f6c6343") && hex.ends_with("0033"))
        hex.remove_suffix(106);
    else if (hex.size() >= 26 && hex.substr(hex.size() - 26).starts_with("fea164736f6c6343") && hex.ends_with("000a"))
        hex.remove_suffix(24);
    return hex;
}

void inspectCode(const std::string& code, J& out)
{
    static const std::map<int, std::string> ops = {{0xf0, "CREATE"},
                                                   {0xf1, "CALL"},
                                                   {0xf2, "CALLCODE"},
                                                   {0xf4, "DELEGATECALL"},
                                                   {0xf5, "CREATE2"},
                                                   {0xfa, "STATICCALL"},
                                                   {0xff, "SELFDESTRUCT"}};
    const auto clone = cloneTarget(code);
    if (!clone.empty())
        out["findings"].push_back({{"source", "clone"}, {"address", clone}, {"evidence", "ERC-1167 runtime"}});
    const auto hex = stripMetadata(std::string_view(code).substr(2));
    std::set<std::string> seen;
    for (size_t pc = 0; pc < hex.size() / 2; ++pc)
    {
        const auto first = hex.data() + pc * 2;
        int op = 0;
        std::from_chars(first, first + 2, op, 16);
        if (op >= 0x60 && op <= 0x7f)
        {
            const size_t size = op - 0x5f;
            if (pc + size >= hex.size() / 2)
            {
                out["unresolved"].push_back("Incomplete PUSH operand at byte " + std::to_string(pc));
                break;
            }
            if (clone.empty() && size == 20)
            {
                const auto literal = "0x" + std::string(hex.substr(2 * (pc + 1), 40));
                if (literal != zeroAddress && literal != "0xffffffffffffffffffffffffffffffffffffffff" &&
                    !seen.contains(literal))
                {
                    if (seen.size() < 128)
                    {
                        seen.insert(literal);
                        out["findings"].push_back({{"source", "literal"},
                                                   {"address", literal},
                                                   {"evidence", "PUSH20 candidate at byte " + std::to_string(pc)}});
                    }
                    else
                        out["truncated"] = true;
                }
            }
            pc += size;
        }
        else if (auto it = ops.find(op); it != ops.end())
        {
            if (out["dynamic_sites"].size() < 256)
                out["dynamic_sites"].push_back({{"pc", pc}, {"op", it->second}});
            else
                out["truncated"] = true;
        }
    }
    if (!out["dynamic_sites"].empty())
        out["unresolved"].push_back("Opcode sites do not establish reachability or executed targets");
}

bool delegates(const std::string& runtime)
{
    J out = {{"truncated", false}};
    inspectCode(lower(runtime), out);
    if (out.at("truncated") == true) return true;
    for (const auto& site : out.at("dynamic_sites"))
        if (site.at("op") == "DELEGATECALL" || site.at("op") == "CALLCODE") return true;
    return false;
}

J beaconCall(const std::string& target, const std::string& beacon)
{
    return J::array({{{"from", target}, {"to", beacon}, {"data", implementationSelector}, {"gas", quantity(100000)}}});
}

[[noreturn]] void unknownVersion()
{
    fail(409, "Supply an explicit ABI for this implementation or use raw data", "abi_version_unknown");
}

J discoveryAbi(Context& c, const J& body, J& out, const std::string& code, const J& block)
{
    if (body.contains("abi")) return body.at("abi");
    try
    {
        auto dep = deployment(c, out.at("address"));
        if (dep.at("code_hash") != out.at("code_hash"))
        {
            out["unresolved"].push_back("Catalogue ABI skipped because runtime code differs at this block");
            return J::array();
        }
        assertCatalogueABI(c, dep, block, code);
        validateAbi(dep.at("abi"));
        return dep.at("abi");
    }
    catch (const Error& e)
    {
        if (e.code == "abi_version_unknown")
            out["unresolved"].push_back("Catalogue ABI skipped because historical version cannot be established");
        else if (e.code == "unknown_contract")
            out["unresolved"].push_back("No ABI in catalogue for getter discovery");
        else
            throw;
        return J::array();
    }
}
} // namespace

// The caller brackets these primary-node reads with canonical block and transaction
// checks. Only the sampled height is recorded, never a guessed upgrade interval.
J sampleProxy(Context& c, const std::string& target, int64_t height, const J& hash)
{
    if (target.empty()) return nullptr;
    const auto tag = quantity(height);
    const auto runtime = [&](const std::string& addr)
    {
        const auto raw = c.rpc("eth_getCode", J::array({addr, tag}));
        if (raw != "0x" && !validRuntime(raw))
            fail(502, "Invalid historical code", "bad_rpc_data");
        return lower(raw.get<std::string>());
    };
    const auto code = runtime(target);
    J out = {{"address", target}, {"block_number", height}, {"block_hash", hash}, {"kind", "none"},
             {"code_hash", nullptr}, {"beacon", nullptr}, {"implementation", nullptr},
             {"implementation_code_hash", nullptr}, {"links", J::array()}, {"truncated", false}};
    if (code == "0x") return out;
    out["code_hash"] = hashHex(code);
    J analysis = {{"truncated", false}, {"findings", J::array()}};
    inspectCode(code, analysis);
    out["truncated"] = analysis.at("truncated");
    for (const auto& finding : analysis.at("findings"))
        if (finding.at("source") == "literal")
            out["links"].push_back({{"to", finding.at("address")}, {"kind", "candidate"}, {"source", "push20"}});
    if (!delegates(code)) return out;
    out["kind"] = "unresolved";
    std::string kind = "eip1167", impl = cloneTarget(code);
    if (impl.empty())
    {
        const auto slot = [&](const std::string& key)
        {
            const auto raw = c.rpc("eth_getStorageAt", J::array({target, key, tag}));
            if (!hashValid(raw)) fail(502, "Invalid historical storage", "bad_rpc_data");
            return addressWord(raw);
        };
        impl = slot(implementationSlot);
        const auto beacon = slot(beaconSlot);
        if (impl.empty() || beacon.empty() || (impl != zeroAddress && beacon != zeroAddress)) return out;
        kind = "eip1967";
        if (beacon != zeroAddress)
        {
            if (beacon == target || runtime(beacon) == "0x") return out;
            out["beacon"] = beacon;
            out["links"].push_back({{"to", beacon}, {"kind", "beacon"}, {"source", "eip1967"}});
            kind = "beacon";
            impl = addressWord(c.rpc("eth_call", J::array({{{"to", beacon}, {"data", implementationSelector}}, tag})));
        }
    }
    if (impl.empty() || impl == zeroAddress || impl == target || out["beacon"] == impl) return out;
    const auto implementation = runtime(impl);
    if (implementation == "0x") return out;
    out["implementation"] = impl;
    out["implementation_code_hash"] = hashHex(implementation);
    out["kind"] = kind;
    out["links"].push_back({{"to", impl}, {"kind", "implementation"}, {"source", kind}});
    return out;
}

J versionAt(Context& c, const std::string& target, const std::string& code, const J& block)
{
    if (!validRuntime(code)) unknownVersion();
    if (!delegates(code)) return J::object();
    const auto read = [&](const std::string& method, const J& args)
    {
        auto addr = addressWord(pinned(c.rpc, method, args, block));
        if (addr.empty()) unknownVersion();
        return addr == zeroAddress ? std::string {} : addr;
    };
    auto implementation = cloneTarget(lower(code));
    std::string beacon;
    if (implementation.empty())
    {
        implementation = read("eth_getStorageAt", {target, implementationSlot});
        beacon = read("eth_getStorageAt", {target, beaconSlot});
        if (!implementation.empty() && !beacon.empty()) unknownVersion();
        if (!beacon.empty()) implementation = read("eth_call", beaconCall(target, beacon));
    }
    if (implementation.empty() || implementation == zeroAddress) unknownVersion();
    const auto implCode = pinned(c.rpc, "eth_getCode", {implementation}, block);
    if (!validRuntime(implCode) || delegates(implCode)) unknownVersion();
    J result = {{"implementation", implementation}, {"implementation_code_hash", hashHex(implCode)}};
    if (!beacon.empty()) result["beacon"] = beacon;
    return result;
}

J graph_detail::discover(Context& c, const J& body)
{
    assertProfile(c);
    fields(body, {"chain_id", "address", "block", "abi"});
    const auto target = address(body.value("address", ""));
    const J tag = body.contains("block") ? body.at("block") : J("latest");
    check(tag == "latest" || tag == "safe" || tag == "finalized" || position(tag), "Invalid block");
    if (body.contains("abi")) validateAbi(body.at("abi"));
    const auto block = header(c.rpc, tag);
    const auto code = pinned(c.rpc, "eth_getCode", {target}, block);
    if (code == "0x") fail(404, "Address has no contract code at this block", "no_code");
    if (!validRuntime(code)) fail(502, "Invalid or excessive contract code", "bad_rpc_data");
    J out = {{"chain_id", c.chainId},
             {"address", target},
             {"block_number", block.at("number")},
             {"block_hash", block.at("hash")},
             {"code_hash", hashHex(code)},
             {"findings", J::array()},
             {"dynamic_sites", J::array()},
             {"unresolved", J::array()},
             {"truncated", false}};
    const auto abi = discoveryAbi(c, body, out, code, block);
    const auto inspectAddress = [&](const std::string& source,
                                    const std::string& evidence,
                                    const std::string& method,
                                    const J& args) -> std::string
    {
        J value;
        try
        {
            value = pinned(c.rpc, method, args, block);
        }
        catch (const Error& e)
        {
            if (e.code == "reorg") throw;
            out["unresolved"].push_back(source + " " + evidence + " read failed");
            return {};
        }
        auto candidate = addressWord(value);
        if (candidate.empty())
            out["unresolved"].push_back(source + " " + evidence + " returned no canonical address word");
        if (candidate.empty() || candidate == zeroAddress) return {};
        out["findings"].push_back({{"source", source}, {"address", candidate}, {"evidence", evidence}});
        return candidate;
    };
    inspectCode(lower(code), out);
    auto implementation =
        inspectAddress("implementation", implementationSlot, "eth_getStorageAt", {target, implementationSlot});
    auto beacon = inspectAddress("beacon", beaconSlot, "eth_getStorageAt", {target, beaconSlot});
    if (!beacon.empty() && implementation.empty())
        inspectAddress("beacon_implementation", beacon + ".implementation()", "eth_call", beaconCall(target, beacon));
    else if (!beacon.empty())
        out["unresolved"].push_back("Both ERC-1967 slots are nonzero. Beacon implementation not queried");

    std::set<std::string> methods;
    for (const auto& f : abi)
    {
        auto mutability = f.value("stateMutability", f.value("constant", false) ? "view" : "");
        if (f.at("type") != "function" || (mutability != "pure" && mutability != "view") ||
            !field(f, "inputs").empty() || field(f, "outputs").size() != 1 ||
            f.at("outputs").at(0).at("type") != "address")
            continue;
        auto data = abiSelector(f);
        if (!methods.insert(data).second) continue;
        if (methods.size() > 16)
        {
            out["truncated"] = true;
            out["unresolved"].push_back("At most 16 address getters are inspected");
            break;
        }
        inspectAddress("getter",
                       abiSignature(f).substr(0, 256),
                       "eth_call",
                       J::array({{{"from", zeroAddress}, {"to", target}, {"data", data}, {"gas", quantity(100000)}}}));
    }
    if (header(c.rpc, block.at("number")).at("hash") != block.at("hash"))
        fail(409, "Block changed during discovery", "reorg");
    return out;
}
} // namespace dcn::contracts
