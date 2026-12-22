#include "parity_traces.hpp"

#include "history_internal.hpp"

#include <map>
#include <tuple>
#include <vector>

namespace dcn::contracts
{
namespace
{
constexpr size_t filterPage = 100;
constexpr size_t filterLimit = 10000;
constexpr size_t frameLimit = 65536;
constexpr size_t pathLimit = 1025;

void valid(bool ok, const char* text)
{
    if (!ok) fail(502, text, "trace_invalid");
}

void limit(bool ok)
{
    if (!ok) fail(413, "Trace result exceeds the configured bounds", "trace_limit");
}

int64_t indexValue(const J& value, int64_t maximum)
{
    if (value.is_string())
    {
        const auto n = number(value);
        valid(n <= static_cast<uint64_t>(maximum), "Out of range trace quantity");
        return static_cast<int64_t>(n);
    }
    valid(value.is_number_integer() && value >= 0 && value <= maximum, "Invalid trace index");
    return value.get<int64_t>();
}

std::string hex(const J& value, size_t bytes)
{
    valid(execution::hexData(value, bytes), "Invalid address or hash in trace");
    return lower(value.get<std::string>());
}

J rpcPage(Context& c, const std::string& method, const J& parameters)
{
    try
    {
        auto response = c.rpc(method, parameters);
        valid(response.is_array(), "Expected an array of traces");
        return response;
    }
    catch (const Error& e)
    {
        if (e.code == "rpc_method_unavailable" || e.rpcCode == -32601 || e.rpcCode == -32004)
            throw Error(503, "Provider does not support " + method, "trace_unavailable", e.rpcCode);
        throw;
    }
}

// Parity suicide traces identify the account being destroyed and its beneficiary.
// A failed CREATE can omit the destination. Preserve that distinction from zero.
J actionFrame(const J& item, const std::string& type)
{
    const auto& action = item.at("action");
    valid(action.is_object(), "Missing trace action");
    const auto error = item.find("error");
    const bool success = error == item.end() || error->is_null();
    valid(success || (error->is_string() && !error->get_ref<const std::string&>().empty()),
          "Invalid trace execution error");
    const auto result = item.find("result");
    const bool destroyed = type == "suicide" || type == "selfdestruct";
    valid(result == item.end() || result->is_null() || result->is_object(), "Invalid trace result");
    valid(!success || destroyed || (result != item.end() && result->is_object()), "Missing successful trace result");
    auto from = hex(action.at(destroyed ? "address" : "from"), 20);
    J to = nullptr, selector = nullptr;
    std::string op;
    if (destroyed)
    {
        op = "SELFDESTRUCT";
        to = hex(action.at("refundAddress"), 20);
    }
    else if (type == "create" || type == "create2")
    {
        const auto method = lower(action.value("creationMethod", type));
        valid(method == "create" || method == "create2", "Unknown contract creation method");
        op = method == "create" ? "CREATE" : "CREATE2";
        if (success) to = hex(result->at("address"), 20);
    }
    else
    {
        valid(type == "call", "Unknown transaction trace type");
        const auto name = lower(action.at("callType").get<std::string>());
        if (name == "call")
            op = "CALL";
        else if (name == "staticcall")
            op = "STATICCALL";
        else if (name == "delegatecall")
            op = "DELEGATECALL";
        else if (name == "callcode")
            op = "CALLCODE";
        else
            valid(false, "Unknown call type");
        to = hex(action.at("to"), 20);
        const auto& input = action.at("input");
        valid(execution::hexData(input), "Invalid trace input");
        const auto& data = input.get_ref<const std::string&>();
        if (data.size() >= 10) selector = lower(data.substr(0, 10));
    }
    return {{"op", op}, {"from", from}, {"to", to}, {"selector", selector}, {"success", success}};
}

using Path = std::vector<int64_t>;
using Key = std::tuple<int64_t, int64_t, Path>;
struct Frame
{
    J row;
    size_t expected;
    size_t seen = 0;
};

// A filter can omit parents, children or whole transactions. Only a full block
// can be checked for a contiguous tree rooted at every canonical transaction.
struct Frames
{
    const J* block;
    int64_t first, last;
    std::string target;
    bool incoming;
    std::map<Key, Frame> frames;
    std::map<int64_t, std::string> anchors;
    std::map<std::pair<int64_t, int64_t>, std::string> identities;
    size_t pathItems = 0;

    Frames(const J* b, int64_t first, int64_t last, std::string target, bool incoming)
        : block(b), first(first), last(last), target(std::move(target)), incoming(incoming)
    {
    }

    void add(const J& item, bool comparePayload)
    {
        const auto height = indexValue(item.at("blockNumber"), execution::safeInteger);
        const auto hash = hex(item.at("blockHash"), 32);
        valid(height >= first && height <= last && (!block || block->at("hash") == hash),
              "Trace does not belong to requested block");
        valid(anchors.try_emplace(height, hash).first->second == hash, "Conflicting trace block hashes");
        const auto type = lower(item.at("type").get<std::string>());
        const bool noTx = (!item.contains("transactionHash") || item.at("transactionHash").is_null()) &&
                          (!item.contains("transactionPosition") || item.at("transactionPosition").is_null());
        if (noTx && target.empty())
        {
            if (type == "reward" || type == "system") return;
            if (type == "call" && hex(item.at("action").at("from"), 20) == "0xfffffffffffffffffffffffffffffffffffffffe")
                return;
        }

        const auto tx = indexValue(item.at("transactionPosition"), execution::safeInteger);
        const auto txHash = hex(item.at("transactionHash"), 32);
        valid(identities.try_emplace(std::make_pair(height, tx), txHash).first->second == txHash,
              "Conflicting transaction identities");
        if (block)
        {
            const auto& ids = block->at("transactions");
            valid(ids.is_array() && static_cast<size_t>(tx) < ids.size() && ids.at(static_cast<size_t>(tx)) == txHash,
                  "Trace disagrees with block transaction order");
        }
        const auto& address = item.at("traceAddress");
        valid(address.is_array(), "Invalid trace path");
        pathItems += address.size();
        limit(address.size() <= pathLimit && pathItems <= 1024 * 1024);
        Path path;
        path.reserve(address.size());
        for (const auto& part : address)
            path.push_back(indexValue(part, frameLimit - 1));
        auto row = actionFrame(item, type);
        const auto subtraces = static_cast<size_t>(indexValue(item.at("subtraces"), frameLimit));
        if (comparePayload)
        {
            row["_children"] = subtraces;
            const auto& action = item.at("action");
            const auto field = type == "call" ? "input" : "init";
            if (action.contains(field))
            {
                const auto& payload = action.at(field);
                valid(execution::hexData(payload), "Invalid trace payload");
                row["_payload"] = hashHex(payload.get_ref<const std::string&>());
            }
        }
        valid(row.at("op") != "SELFDESTRUCT" || subtraces == 0, "Invalid destruction subtree");
        valid(!path.empty() || row.at("op") == "CALL" || row.at("op") == "CREATE", "Invalid root operation");
        valid(target.empty() || row.at(incoming ? "to" : "from") == target, "Trace violates the address filter");
        row["tx_index"] = tx;
        row["tx_hash"] = txHash;
        row["depth"] = path.size();
        if (!block)
        {
            row["height"] = height;
            row["hash"] = hash;
        }
        valid(frames.emplace(Key {height, tx, std::move(path)}, Frame {std::move(row), subtraces}).second,
              "Repeated trace path or non-advancing page");
    }

    J finish()
    {
        size_t roots = 0;
        const bool full = target.empty();
        // Lexicographic path order visits all ancestors before their descendants.
        for (auto& [key, frame] : frames)
        {
            const auto& [height, tx, path] = key;
            auto& row = frame.row;
            J inherited = false;
            if (path.empty())
                ++roots;
            else
            {
                auto parent = frames.find(Key {height, tx, Path(path.begin(), path.end() - 1)});
                valid(!full || parent != frames.end(), "Missing trace parent");
                if (parent == frames.end())
                    inherited = nullptr;
                else
                {
                    auto& p = parent->second;
                    const auto child = static_cast<size_t>(path.back());
                    valid(child < p.expected && (!full || child == p.seen), "Inconsistent trace child index");
                    ++p.seen;
                    inherited = p.row.at("reverted");
                }
            }
            row["reverted"] = row.at("success") == false ? J(true) : inherited;
            row["trace_address"] = path;
        }
        if (full) valid(roots == block->at("transactions").size(), "Missing transaction trace");
        J out = J::array();
        for (auto& [key, frame] : frames)
        {
            valid(!full || frame.seen == frame.expected, "Incomplete trace subtree");
            out.push_back(std::move(frame.row));
        }
        return out;
    }
};

J load(Context& c, const J* block, int64_t first, int64_t last, const std::string& filter,
       const std::string& direction, bool probe = false, bool comparePayload = false)
{
    Frames result(block, first, last, filter, direction == "in");
    try
    {
        if (filter.empty())
        {
            auto items = rpcPage(c, "trace_block", J::array({quantity(first)}));
            limit(items.size() <= frameLimit);
            for (const auto& item : items)
                result.add(item, comparePayload);
        }
        else
        {
            const auto field = result.incoming ? "toAddress" : "fromAddress";
            const auto count = probe ? size_t {1} : filterPage;
            J query = {{"fromBlock", quantity(first)},
                       {"toBlock", quantity(last)},
                       {field, J::array({filter})},
                       {"count", count}};
            for (size_t after = 0;;)
            {
                query["after"] = after;
                auto page = rpcPage(c, "trace_filter", J::array({query}));
                valid(page.size() <= count, "Provider ignored trace page size");
                limit(after + page.size() <= filterLimit);
                for (const auto& item : page)
                    result.add(item, comparePayload);
                after += page.size();
                if (probe || page.size() < count) break;
            }
        }
        return result.finish();
    }
    catch (const J::exception&)
    {
        fail(502, "Malformed provider trace", "trace_invalid");
    }
    catch (const Error& e)
    {
        if (e.code == "bad_rpc_data") fail(502, "Invalid provider trace quantity", "trace_invalid");
        throw;
    }
}
} // namespace

J fetchTraces(
    Context& c, const std::string& method, const J& block, const std::string& account, const std::string& direction,
    bool comparePayload)
{
    check(method == "trace_block" || method == "trace_filter", "Invalid trace method");
    const bool filtered = method == "trace_filter";
    check(filtered ? (!account.empty() && (direction == "in" || direction == "out")) : account.empty(),
          "Invalid trace filter");
    const auto height = indexValue(block.at("number"), execution::safeInteger);
    valid(block.at("transactions").is_array() && execution::hexData(block.at("hash"), 32), "Invalid canonical block");
    return load(c, &block, height, height, filtered ? address(account) : "", direction, false, comparePayload);
}

J fetchTraceRange(Context& c, int64_t first, int64_t last, const std::string& account, const std::string& direction,
                  bool comparePayload)
{
    check(first >= 0 && last >= first && last <= execution::safeInteger && last - first < 10000,
          "Invalid trace filter range");
    check(direction == "in" || direction == "out", "Invalid trace direction");
    return load(c, nullptr, first, last, address(account), direction, false, comparePayload);
}

void probeTraceFilter(Context& c, const J& block, const J& frames)
{
    const auto height = indexValue(block.at("number"), execution::safeInteger);
    const J* target = nullptr;
    for (const auto& frame : frames)
        if (frame.at("op") == "CALL")
        {
            target = &frame;
            break;
        }
    // Blocks with only contract creations still have a known sender.
    const bool incoming = target != nullptr;
    if (!target && !frames.empty()) target = &frames.front();
    const auto account = target ? target->at(incoming ? "to" : "from").get<std::string>()
                                : "0x0000000000000000000000000000000000000000";
    const auto sample = load(c, &block, height, height, account, incoming ? "in" : "out", true);
    if (!target)
    {
        valid(block.at("transactions").empty() && sample.empty(), "Missing positive trace fixture");
        return;
    }
    valid(!sample.empty(), "Filter missed a verified transaction");
    // A sparse filter lacks the ancestor information needed to compare inherited reverts.
    for (const auto& frame : frames)
    {
        bool matches = true;
        for (const auto field : {"tx_hash", "trace_address", "op", "from", "to", "selector", "success"})
            if (frame.at(field) != sample.front().at(field))
            {
                matches = false;
                break;
            }
        if (matches) return;
    }
    fail(502, "Filtered frame differs from full trace", "trace_invalid");
}
} // namespace dcn::contracts
