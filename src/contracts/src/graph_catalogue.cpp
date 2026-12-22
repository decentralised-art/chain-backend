#include "graph_internal.hpp"
#include "history.hpp"
#include "tx.hpp"

#include <charconv>
#include <string_view>

namespace dcn::contracts::graph_detail
{
namespace
{
constexpr std::string_view firstChars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_$";
constexpr std::string_view nameChars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_$0123456789";

std::string fullParams(const J& params)
{
    std::string result = "(";
    for (const auto& p : params)
    {
        if (result.size() > 1) result += ", ";
        std::string type = p.at("type");
        if (type.starts_with("tuple"))
            type = fullParams(p.at("components")) + type.substr(5);
        else if (type == "int" || type.starts_with("int["))
            type.insert(3, "256");
        else if (type == "uint" || type.starts_with("uint["))
            type.insert(4, "256");
        result += type;
        if (p.value("indexed", false)) result += " indexed";
        if (!p.value("name", "").empty()) result += " " + p.at("name").get<std::string>();
    }
    return result + ")";
}

// Parse both canonical query signatures and full event signatures persisted in role specs.
// Type validation and canonical spellings use the same ABI codec as contract calls.
class FragmentReader
{
    std::string_view text;
    bool full;
    bool take(char ch)
    {
        if (text.empty() || text.front() != ch) return false;
        text.remove_prefix(1);
        return true;
    }
    std::string identifier()
    {
        check(!text.empty() && firstChars.find(text.front()) != std::string_view::npos, "Invalid ABI identifier");
        auto name = text.substr(0, text.find_first_not_of(nameChars));
        text.remove_prefix(name.size());
        return std::string(name);
    }
    J params(int depth)
    {
        check(depth <= 32 && take('('), "Invalid ABI parameter list");
        J list = J::array();
        if (take(')')) return list;
        do
        {
            if (full) take(' ');
            J param = {{"name", ""}};
            std::string type;
            if (text.starts_with('('))
            {
                type = "tuple";
                param["components"] = params(depth + 1);
            }
            else
                type = identifier();
            while (take('['))
            {
                auto size = text.substr(0, text.find_first_not_of("0123456789"));
                text.remove_prefix(size.size());
                check(take(']'), "Invalid ABI array");
                type += "[" + std::string(size) + "]";
            }
            param["type"] = type;
            if (full && !depth)
            {
                param["indexed"] =
                    text.starts_with(" indexed ") || text.starts_with(" indexed,") || text.starts_with(" indexed)");
                if (param.at("indexed") == true) text.remove_prefix(8);
            }
            if (full && take(' ')) param["name"] = identifier();
            list.push_back(std::move(param));
        } while (take(','));
        check(take(')'), "Invalid ABI parameter list");
        return list;
    }

public:
    FragmentReader(std::string_view raw, bool event) : text(raw), full(event) { }
    J read(bool allowNameOnly)
    {
        auto name = identifier();
        if (text.empty() && allowNameOnly) return {{"name", name}};
        J f = {{"type", full ? "event" : "function"}, {"name", name}, {"inputs", params(0)}};
        check(text.empty(), "Invalid ABI signature");
        if (full)
            f["anonymous"] = false;
        else
        {
            f["outputs"] = J::array();
            f["stateMutability"] = "nonpayable";
        }
        validateAbi(J::array({f}));
        return f;
    }
};

std::pair<J, J> methodFilter(const J& q)
{
    J name, inputs;
    if (q.contains("q_method"))
    {
        const auto method = q.at("q_method").get<std::string>();
        check(method.size() <= 512, "Invalid q_method");
        const auto f = FragmentReader(method, false).read(true);
        name = f.at("name");
        if (f.contains("inputs"))
        {
            check(abiSignature(f) == method, "Expected a canonical ABI signature");
            inputs = method.substr(name.get_ref<const std::string&>().size() + 1,
                                   method.size() - name.get_ref<const std::string&>().size() - 2);
        }
    }
    if (q.contains("q_abi"))
    {
        const auto types = q.at("q_abi").get<std::string>();
        check(types.size() <= 509, "Invalid q_abi");
        const std::string signature = "f(" + types + ")";
        check(abiSignature(FragmentReader(signature, false).read(false)) == signature,
              "Expected a canonical ABI signature");
        check(inputs.is_null() || inputs == types, "q_method and q_abi refer to different signatures");
        inputs = types;
    }
    return {name, inputs};
}

void inputTypes(sqlite3_context* context, int, sqlite3_value** arguments) noexcept
{
    try
    {
        const auto raw = sqlite3_value_text(arguments[0]);
        if (!raw) return sqlite3_result_null(context);
        const auto sig = abiSignature(J::parse(raw, raw + sqlite3_value_bytes(arguments[0])));
        const auto begin = sig.find('(') + 1;
        sqlite3_result_text(context, sig.data() + begin, static_cast<int>(sig.size() - begin - 1), SQLITE_TRANSIENT);
    }
    catch (...)
    {
        sqlite3_result_null(context);
    }
}
} // namespace

std::string eventSpec(const J& fragment)
{
    return "event " + fragment.at("name").get<std::string>() + fullParams(fragment.at("inputs"));
}

J parseEvent(const std::string& event)
{
    requireRule(event.starts_with("event "), "Expected event descriptor");
    return FragmentReader(std::string_view(event).substr(6), true).read(false);
}

int64_t queryNumber(const J& q, const std::string& key, int64_t fallback)
{
    if (!q.contains(key)) return fallback;
    check(q.at(key).is_string(), "Invalid " + key);
    const auto& text = q.at(key).get_ref<const std::string&>();
    int64_t value = 0;
    auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    check(parsed.ec == std::errc {} && parsed.ptr == text.data() + text.size() && value >= 0 && value <= maxPosition &&
              std::to_string(value) == text,
          "Invalid " + key);
    return value;
}

bool queryFlag(const J& q, const std::string& key)
{
    if (!q.contains(key)) return false;
    check(q.at(key) == "true" || q.at(key) == "false", "Invalid " + key + " flag");
    return q.at(key) == "true";
}

J searchCatalogue(Context& c, const J& q)
{
    fields(q, {"chain_id", "q", "limit", "offset", "q_method", "q_abi", "q_status", "q_used"});
    auto search = q.value("q", "");
    check(search.size() <= 128, "Invalid q");
    auto limit = queryNumber(q, "limit", 25), offset = queryNumber(q, "offset", 0);
    check(limit >= 1 && limit <= 100, "Invalid limit");
    auto args = J::array({c.chainId, search, search});
    std::string where = R"( FROM evm_contracts c WHERE c.chain_id=?
        AND (instr(lower(c.name),lower(?)) OR instr(c.address,lower(?))))";
    if (q.contains("q_method") || q.contains("q_abi"))
    {
        auto [name, inputs] = methodFilter(q);
        check(sqlite3_create_function_v2(c.db,
                                         "evm_input_types",
                                         1,
                                         SQLITE_UTF8 | SQLITE_DETERMINISTIC | SQLITE_DIRECTONLY,
                                         nullptr,
                                         inputTypes,
                                         nullptr,
                                         nullptr,
                                         nullptr) == SQLITE_OK,
              "Could not initialize ABI filter",
              500);
        where += R"( AND EXISTS(SELECT 1 FROM json_each(c.abi) f
            WHERE json_extract(f.value,'$.type')='function'
            AND (? IS NULL OR json_extract(f.value,'$.name')=?)
            AND (? IS NULL OR evm_input_types(f.value)=?)))";
        for (const auto& item : {name, name, inputs, inputs})
            args.push_back(item);
    }
    if (q.contains("q_status"))
    {
        const auto& status = q.at("q_status");
        check(status == "compiled" || status == "declared", "Invalid q_status");
        where += R"( AND EXISTS(SELECT 1 FROM evm_provenance p WHERE p.tx_hash=c.tx_hash
            AND coalesce(json_extract(p.detail,'$.artifact_status'),json_extract(p.detail,'$.abi_status'))=?))";
        args.push_back(status);
    }
    J revision;
    if (q.contains("q_used"))
    {
        const auto used = queryFlag(q, "q_used");
        assertProfile(c);
        auto status = historyStatus(c);
        if (!status.value("complete", false) || status.value("stale", false) ||
            status.at("tip") != status.at("indexed_through"))
            fail(409, "Usage search requires a complete current execution index", "incomplete_range");
        revision = status.at("revision");
        where += R"( AND c.block_number<=? AND (c.block_number<? OR EXISTS(
          SELECT 1 FROM evm_history_blocks b WHERE b.chain_id=c.chain_id AND b.height=c.block_number AND b.hash=c.block_hash))
          AND EXISTS(SELECT 1 FROM evm_observations o WHERE o.chain_id=c.chain_id AND o.target=c.address
          AND o.height BETWEEN max(c.block_number,?) AND ? AND o.kind='call'
          AND json_extract(o.body,'$.op') IN ('TX','CALL','CALLCODE','DELEGATECALL','STATICCALL')
          AND json_extract(o.body,'$.success')=1 AND json_extract(o.body,'$.reverted')=0)=?)";
        for (auto key : {"tip", "from_block", "from_block", "tip"})
            args.push_back(status.at(key));
        args.push_back(static_cast<int>(used));
    }
    args.push_back(limit);
    args.push_back(offset);
    auto page = rows(c.db,
                     R"(WITH matching AS MATERIALIZED (
        SELECT c.chain_id,c.address,c.name,c.owner,c.tx_hash,c.block_number,c.block_hash,c.code_hash)" +
                         where +
                         R"(), page AS (SELECT * FROM matching ORDER BY block_number DESC,address LIMIT ? OFFSET ?)
        SELECT n.total,page.* FROM (SELECT count(*) total FROM matching) n LEFT JOIN page ON 1
        ORDER BY page.block_number DESC,page.address)",
                     args);
    if (!revision.is_null() &&
        field(row(c.db, "SELECT revision FROM evm_history_progress WHERE chain_id=?", {c.chainId}), "revision") !=
            revision)
        fail(409, "Execution index changed during usage search", "incomplete_range");
    auto total = page.at(0).at("total");
    if (page.at(0).at("address").is_null()) page.clear();
    for (auto& item : page)
        item.erase("total");
    return {{"total", total}, {"items", page}, {"catalogue_anchor", assertCatalogue(c)}};
}
} // namespace dcn::contracts::graph_detail
