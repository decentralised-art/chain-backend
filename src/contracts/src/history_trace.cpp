#include "history_internal.hpp"
#include "tx_internal.hpp"

#include <algorithm>
#include <asio/post.hpp>
#include <asio/thread_pool.hpp>
#include <charconv>
#include <future>
#include <limits>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace dcn::contracts
{
namespace execution
{
void evidence(bool ok, const char* message)
{
    if (!ok) fail(502, message, "incomplete_evidence");
}

namespace
{
bool hexDigits(std::string_view s) { return s.find_first_not_of("0123456789abcdefABCDEF") == std::string_view::npos; }
} // namespace

bool hexData(const J& value, size_t bytes)
{
    if (!value.is_string()) return false;
    const auto& text = value.get_ref<const std::string&>();
    return text.starts_with("0x") && text.size() % 2 == 0 &&
           (bytes == std::string::npos || text.size() == bytes * 2 + 2) && hexDigits(std::string_view(text).substr(2));
}

void ensureBlock(const Rpc& rpc, const J& block)
{
    if (header(rpc, block.at("number")).at("hash") != block.at("hash"))
        fail(409, "Block changed while evaluating execution", "reorg");
}

J diagnostic(const Error& e)
{
    const auto& code = e.code;
    const bool safe = !code.empty() && code.size() <= 48 &&
                      code.find_first_not_of("abcdefghijklmnopqrstuvwxyz_") == std::string::npos;
    const bool limit = code == "trace_limit" || code == "block_limit" || code == "too_large";
    const bool invalid = code == "invalid_trace" || code == "incomplete_evidence" || code == "bad_rpc_data";
    return {{"error", safe ? code : "trace_unavailable"},
            {"category",
             limit     ? "limit"
             : invalid ? "evidence"
                       : "temporary"}};
}

namespace
{
void valid(bool ok, const char* reason)
{
    if (!ok) fail(422, reason, "invalid_trace");
}

bool bounded(const J& value, int64_t max = safeInteger)
{
    return value.is_number_integer() && value >= 0 && value <= max;
}

bool creation(const J& op) { return op == "CREATE" || op == "CREATE2"; }

J account(const J& value)
{
    if (value.is_null()) return nullptr;
    valid(hexData(value, 20), "Invalid frame address");
    return lower(value.get<std::string>());
}

std::string word(const J& stack, size_t pos = 1)
{
    valid(stack.is_array() && stack.size() >= pos && stack.at(stack.size() - pos).is_string(),
          "Missing EVM stack word");
    std::string_view value = stack.at(stack.size() - pos).get_ref<const std::string&>();
    if (value.starts_with("0x")) value.remove_prefix(2);
    valid(!value.empty() && value.size() <= 64 && hexDigits(value), "Invalid EVM stack word");
    return "0x" + std::string(64 - value.size(), '0') + lower(std::string(value));
}

std::string addressWord(const J& stack, size_t pos = 1) { return "0x" + word(stack, pos).substr(26); }

bool validExit(const J& last, bool success)
{
    const auto& op = last.at("op");
    const auto error = last.find("error");
    const bool errored = error != last.end() && error->is_string() && !error->get_ref<const std::string&>().empty();
    if (success) return (op == "RETURN" || op == "STOP" || op == "SELFDESTRUCT") && !errored;
    return (op == "REVERT" && last.at("stack").size() >= 2) || op == "INVALID" || errored ||
           (last.contains("gasCost") && last.contains("gas") && bounded(last.at("gasCost")) &&
            bounded(last.at("gas")) && last.at("gasCost") > last.at("gas"));
}

void resolveChild(J& frame, const J& stack)
{
    auto result = word(stack);
    if (creation(frame.at("op")))
    {
        valid(result.find_first_not_of('0', 2) >= 26, "Invalid creation result");
        if (result.find_first_not_of('0', 2) != std::string::npos)
        {
            frame["success"] = true;
            frame["to"] = "0x" + result.substr(26);
        }
    }
    else
    {
        valid(result.find_first_not_of('0', 2) >= 65 && (result.back() == '0' || result.back() == '1'),
              "Invalid call result");
        frame["success"] = result.back() == '1';
    }
}

// Verify each machine transition from pre-instruction stacks. A branch target
// must be a JUMPDEST, even if the offset happens to be the next instruction.
void verifyStep(const J& current, const J* previous, const J& fees)
{
    evidence(current.contains("pc") && bounded(current.at("pc")), "Missing program counter");
    const auto pc = current.at("pc").get<int64_t>();
    const auto& stack = current.at("stack");
    if (!previous || current.at("depth") > previous->at("depth"))
    {
        evidence(pc == 0 && stack.empty(), "Missing beginning of execution");
        return;
    }
    if (current.at("depth") != previous->at("depth")) return;
    const auto& op = previous->at("op").get_ref<const std::string&>();
    if (!fees.is_null() && (op == "GASPRICE" || op == "BASEFEE"))
        evidence(uintDecimal(word(stack)) == fees.at(op).get<std::string>(),
                 "Node did not preserve the proposed fee context");
    if (op == "JUMP" ||
        (op == "JUMPI" && word(previous->at("stack"), 2).find_first_not_of('0', 2) != std::string::npos))
    {
        const auto dest = word(previous->at("stack"));
        evidence(current.at("op") == "JUMPDEST" && dest.find_first_not_of('0', 2) >= 52 &&
                     number(dest) == static_cast<uint64_t>(pc),
                 "Incorrect branch destination");
        return;
    }
    int skip = 0;
    if (op.starts_with("PUSH"))
    {
        auto [end, err] = std::from_chars(op.data() + 4, op.data() + op.size(), skip);
        evidence(err == std::errc {} && end == op.data() + op.size() && skip >= 0 && skip <= 32, "Invalid PUSH opcode");
    }
    evidence(pc == previous->at("pc").get<int64_t>() + 1 + skip, "Unexplained gap in execution steps");
    evidence(op != "STOP" && op != "RETURN" && op != "REVERT" && op != "SELFDESTRUCT" && op != "INVALID",
             "Execution continued after exit");
}

// Frame indexes remain valid when the vectors grow. Resolve CREATE targets and
// caller outcomes before assigning storage context and ancestor rollback flags.
J decode(const J& trace, const J& tx, bool verify, const J& fees, std::string* path)
{
    valid(trace.contains("structLogs") && trace.at("structLogs").is_array() && trace.contains("failed") &&
              trace.at("failed").is_boolean(),
          "Expected a full opcode trace");
    const auto& logs = trace.at("structLogs");
    const bool success = !trace.at("failed").get<bool>();
    valid(!tx.contains("success") || tx.at("success") == success, "Trace and receipt have different outcomes");
    J sender = account(tx.value("from", J(nullptr)));
    J target = account(tx.value("to", J(nullptr)));
    J frames = J::array();
    frames.push_back({{"path", J::array()},
                      {"op", target.is_null() ? "CREATE" : "TX"},
                      {"to", target.is_null() ? account(tx.value("contractAddress", J(nullptr))) : target},
                      {"step", 0},
                      {"entered", !logs.empty()},
                      {"success", success}});
    J accesses = J::array();
    std::vector<size_t> active {0}, parent {0}, children {0}, owners;
    size_t pending = 0;
    size_t pathBytes = 0;
    for (size_t step = 0; step < logs.size(); ++step)
    {
        const auto& log = logs[step];
        valid(log.contains("depth") && bounded(log.at("depth"), 1024) && log.at("depth") >= 1, "Invalid EVM depth");
        valid(log.contains("op") && log.at("op").is_string() && log.contains("stack") && log.at("stack").is_array() &&
                  log.at("stack").size() <= 1024,
              "Expected an opcode with stack data");
        const auto& op = log.at("op").get_ref<const std::string&>();
        valid(!op.empty() && op.size() <= 128, "Invalid opcode name");
        const auto& stack = log.at("stack");
        const size_t depth = log.at("depth").get<size_t>();
        if (verify) verifyStep(log, step ? &logs[step - 1] : nullptr, fees);
        if (path)
        {
            // Fixed-size fields plus a length-prefixed opcode are injective.
            // Compare control flow directly without retaining either stack log.
            const uint64_t pc = log.at("pc").get<uint64_t>();
            path->append(reinterpret_cast<const char*>(&depth), sizeof(depth));
            path->append(reinterpret_cast<const char*>(&pc), sizeof(pc));
            path->push_back(static_cast<char>(op.size()));
            path->append(op);
        }
        if (depth == active.size() + 1 && pending)
        {
            frames[pending]["entered"] = true;
            active.push_back(pending);
        }
        else if (depth + 1 == active.size())
        {
            auto& done = frames[active.back()];
            active.pop_back();
            resolveChild(done, stack);
            valid(validExit(logs[step - 1], done.at("success").get<bool>()), "Missing child exit");
            const auto& caller = logs[done.at("step").get<size_t>()];
            if (caller.contains("pc"))
                valid(log.contains("pc") && bounded(caller.at("pc")) &&
                          log.at("pc") == caller.at("pc").get<int64_t>() + 1,
                      "Missing caller continuation");
        }
        else
        {
            valid(depth == active.size(), "Unexpected frame depth change");
            if (pending) resolveChild(frames[pending], stack);
        }
        pending = 0;
        const auto current = active.back();
        const bool call = op == "CALL" || op == "STATICCALL" || op == "CALLCODE" || op == "DELEGATECALL";
        const bool store = op == "SSTORE" || op == "TSTORE";
        const bool storage = op == "SLOAD" || op == "TLOAD" || store;
        const bool external = op == "BALANCE" || op == "EXTCODESIZE" || op == "EXTCODEHASH" || op == "EXTCODECOPY" ||
                              op == "SELFDESTRUCT";
        if (call || op == "CREATE" || op == "CREATE2")
        {
            if (frames.size() >= 4096) fail(422, "Trace exceeds 4096 frames", "trace_limit");
            J childPath = frames[current].at("path");
            childPath.push_back(children[current]++);
            pathBytes += childPath.size() * sizeof(J);
            pending = frames.size();
            frames.push_back({{"path", std::move(childPath)},
                              {"op", op},
                              {"to", call ? J(addressWord(stack, 2)) : J(nullptr)},
                              {"entered", false},
                              {"success", false},
                              {"step", step}});
            parent.push_back(current);
            children.push_back(0);
        }
        else if (storage || external || op == "SELFBALANCE")
        {
            if (accesses.size() >= 16384) fail(422, "Trace exceeds 16384 accesses", "trace_limit");
            pathBytes += frames[current].at("path").size() * sizeof(J);
            owners.push_back(current);
            accesses.push_back({{"op", op},
                                {"step", step},
                                {"slot", storage ? J(word(stack)) : J(nullptr)},
                                {"value", store ? J(word(stack, 2)) : J(nullptr)},
                                {"to", external ? J(addressWord(stack)) : J(nullptr)}});
        }
        if (pathBytes > blockBudget) fail(422, "Trace paths exceed memory budget", "trace_limit");
    }
    valid(active.size() == 1, "Trace ends in a nested frame");
    valid(logs.empty() || validExit(logs.back(), success), "Missing root exit");
    for (size_t i = 0; i < frames.size(); ++i)
    {
        auto& f = frames[i];
        f["from"] = i ? frames[parent[i]].at("context") : sender;
        f["context"] = (f.at("op") == "DELEGATECALL" || f.at("op") == "CALLCODE") ? f.at("from") : f.at("to");
        f["reverted"] = !f.at("success").get<bool>() || (i && frames[parent[i]].at("reverted").get<bool>());
    }
    for (size_t i = 0; i < accesses.size(); ++i)
    {
        auto& a = accesses[i];
        const auto& f = frames[owners[i]];
        a["path"] = f.at("path");
        a["from"] = f.at("context");
        if (a.at("to").is_null()) a["to"] = f.at("context");
        a["reverted"] = f.at("reverted");
    }
    J out;
    out["frames"] = std::move(frames);
    out["accesses"] = std::move(accesses);
    return out;
}
} // namespace
} // namespace execution

J decodeTrace(const J& trace, const J& tx) { return execution::decode(trace, tx, false, nullptr, nullptr); }
} // namespace dcn::contracts

namespace dcn::contracts::execution
{
namespace
{
bool precompile(const std::string& target) { return target.find_first_not_of('0', 2) == 41 && target.back() <= 'a'; }

// An empty trace can describe a precompile, an empty account or an immediate
// STOP. For mined transactions verify both states bordering the block.
void inert(const Rpc& rpc, const J& block, const std::string& target, bool simulation)
{
    auto checkCode = [&](const J& point)
    {
        auto code = pinned(rpc, "eth_getCode", J::array({target}), point);
        evidence(hexData(code) && (code == "0x" || code.get_ref<const std::string&>().starts_with("0x00")),
                 "Empty trace at an address with code");
    };
    if (!simulation && block.at("number") > 0)
        checkCode({{"number", block.at("number").get<int64_t>() - 1}, {"hash", block.at("parent")}});
    checkCode(block);
}

void checkEmptyFrames(const Rpc& rpc,
                      const J& block,
                      const J& tx,
                      const J& logs,
                      const J& frames,
                      const std::string& output,
                      bool simulation)
{
    std::unordered_set<std::string> checked, created;
    for (const auto& frame : frames)
    {
        const auto target = frame.at("to").is_null() ? std::string {} : frame.at("to").get<std::string>();
        const bool creates = creation(frame.at("op"));
        if (creates && !target.empty()) created.insert(target);
        if (frame.at("entered") == true) continue;
        const bool root = frame.at("path").empty();
        if (creates)
        {
            if (root)
            {
                const auto& data = tx.at("data").get_ref<const std::string&>();
                evidence((data == "0x" || data.starts_with("0x00")) && frame.at("success") == true && output == "0x",
                         "Missing creation trace");
            }
            else
                evidence(word(logs.at(frame.at("step").get<size_t>()).at("stack"), 3).find_first_not_of('0', 2) ==
                             std::string::npos,
                         "Missing creation steps");
            continue;
        }
        if (precompile(target)) continue;
        if (root) evidence(frame.at("success") == true && output == "0x", "Missing contract steps");
        evidence(!created.contains(target), "Unverifiable call into a newly created account");
        if (!checked.insert(target).second) continue;
        if (checked.size() > 128) fail(422, "Too many distinct empty frame targets", "trace_limit");
        inert(rpc, block, target, simulation);
    }
}

void checkReceipt(const J& block, const J& tx, const J& receipt)
{
    evidence(receipt.is_object() && hexData(receipt.at("blockHash"), 32) &&
                 J(lower(receipt.at("blockHash").get<std::string>())) == block.at("hash") &&
                 hexData(receipt.at("transactionHash"), 32) &&
                 J(lower(receipt.at("transactionHash").get<std::string>())) == tx.at("txHash") &&
                 number(receipt.at("blockNumber")) == block.at("number") &&
                 number(receipt.at("transactionIndex")) == tx.at("txIndex") && number(receipt.at("status")) <= 1 &&
                 account(receipt.at("from")) == tx.at("from") && account(receipt.at("to")) == tx.at("to"),
             "Receipt does not match the block and transaction");
}

struct TraceBudget
{
    int saved = traceBudgetMiB;
    explicit TraceBudget(int budget) { traceBudgetMiB = budget; }
    ~TraceBudget() { traceBudgetMiB = saved; }
};

J project(const Rpc& rpc, const J& block, const J& tx, bool heavy, const J& call, const J& fees, std::string* path)
{
    static const J options = {{"disableMemory", true}, {"disableStorage", true}};
    const bool simulation = !call.is_null();
    TraceBudget budget(heavy ? 64 : traceBudgetMiB);
    const auto trace = simulation
                           ? rpc("debug_traceCall", {call, quantity(block.at("number").get<uint64_t>()), options})
                           : rpc("debug_traceTransaction", {tx.at("txHash"), options});
    evidence(trace.contains("gas") && bounded(trace.at("gas")), "Missing execution gas");
    if (!simulation) evidence(trace.at("gas") == tx.at("gas"), "Trace gas differs from receipt");
    evidence(trace.contains("structLogs") && trace.at("structLogs").is_array(), "Missing trace steps");
    const auto& logs = trace.at("structLogs");
    if (logs.size() > (heavy ? 250000u : 100000u)) fail(422, "Trace exceeds the step budget", "trace_limit");
    auto output = trace.at("returnValue").get<std::string>();
    if (!output.starts_with("0x")) output = "0x" + output;
    evidence(hexData(output), "Invalid trace result");
    auto tree = decode(trace, tx, true, fees, path);
    checkEmptyFrames(rpc, block, tx, logs, tree.at("frames"), output, simulation);
    J result = {{"raw", lower(std::move(output))},
                {"success", !trace.at("failed").get<bool>()},
                {"gas", trace.at("gas")},
                {"steps", logs.size()}};
    result["tree"] = std::move(tree);
    return result;
}
} // namespace

J traceEvidence(Context& c, const J& block, const J& tx, bool heavy, const J& call, const J& fees)
{
    try
    {
        std::string path;
        auto primary = project(c.rpc, block, tx, heavy, call, fees, c.reference ? &path : nullptr);
        if (c.reference)
        {
            if (call.is_null())
            {
                auto receipt = c.reference("eth_getTransactionReceipt", J::array({tx.at("txHash")}));
                checkReceipt(block, tx, receipt);
                evidence((number(receipt.at("status")) == 1) == tx.at("success").get<bool>() &&
                             number(receipt.at("gasUsed")) == primary.at("gas") &&
                             (tx.at("contractAddress").is_null() ||
                              account(receipt.at("contractAddress")) == tx.at("contractAddress")),
                         "Control receipt disagrees with primary execution");
            }
            std::string secondPath;
            auto control = project(c.reference, block, tx, heavy, call, fees, &secondPath);
            evidence(primary == control && path == secondPath, "Execution traces disagree");
            if (!call.is_null())
                evidence(header(c.reference, block.at("number")).at("hash") == block.at("hash"),
                         "Control call block changed");
        }
        primary["evidence_source"] = c.reference ? "compared" : "primary";
        return primary;
    }
    catch (const Error& e)
    {
        if (c.reference && (e.code == "invalid_trace" || e.code == "bad_rpc_data"))
            fail(502, "Could not verify both traces", "incomplete_evidence");
        throw;
    }
    catch (const J::exception&)
    {
        fail(502, "Malformed execution trace or receipt", "incomplete_evidence");
    }
}

namespace
{
J transaction(Context& c, const J& block, const J& raw, size_t i, const J& receipts)
{
    evidence(hexData(raw.at("hash"), 32) && hexData(raw.at("blockHash"), 32) &&
                 J(lower(raw.at("blockHash").get<std::string>())) == block.at("hash") &&
                 number(raw.at("blockNumber")) == block.at("number") && number(raw.at("transactionIndex")) == i &&
                 hexData(raw.at("input")) && hexData(raw.at("from"), 20),
             "Transaction does not match the requested block");
    J tx = {{"txHash", lower(raw.at("hash").get<std::string>())},
            {"txIndex", i},
            {"from", account(raw.at("from"))},
            {"to", account(raw.at("to"))},
            {"data", lower(raw.at("input").get<std::string>())},
            {"value", tx::rpcAmount(raw.at("value"))},
            {"rawOutput", "0x"},
            {"contractAddress", nullptr}};
    const auto receipt =
        receipts.is_array() ? receipts.at(i) : c.rpc("eth_getTransactionReceipt", J::array({tx.at("txHash")}));
    checkReceipt(block, tx, receipt);
    tx["success"] = number(receipt.at("status")) == 1;
    tx["gas"] = number(receipt.at("gasUsed"));
    if (tx.at("success") == true && tx.at("to").is_null())
    {
        evidence(hexData(receipt.at("contractAddress"), 20), "Missing creation address");
        tx["contractAddress"] = account(receipt.at("contractAddress"));
    }
    if (!c.traceAddresses.empty())
    {
        auto watched = [&](const J& account)
        { return account.is_string() && c.traceAddresses.contains(account.get_ref<const std::string&>()); };
        bool selected = watched(tx.at("to")) || watched(tx.at("contractAddress"));
        const auto& logs = receipt.at("logs");
        evidence(logs.is_array(), "Missing receipt log set");
        for (const auto& log : logs)
        {
            const auto emitter = account(log.at("address"));
            evidence(!emitter.is_null() && J(lower(log.at("blockHash"))) == block.at("hash") &&
                         J(lower(log.at("transactionHash"))) == tx.at("txHash") &&
                         number(log.at("transactionIndex")) == i &&
                         number(log.at("blockNumber")) == block.at("number") && !log.value("removed", false),
                     "Invalid receipt log identity");
            selected |= watched(emitter);
        }
        tx["selected"] = selected;
    }
    return tx;
}

asio::thread_pool& historyWorkers()
{
    static asio::thread_pool pool(4);
    return pool;
}

// A batch owns all its futures until completion. A failed projection cannot
// leak unfinished requests into the next block or publish partial evidence.
template<class Work, class Accept>
void batch(size_t first, size_t count, Work work, Accept accept)
{
    if (count == 1) return accept(first, work(first));
    std::vector<std::future<J>> pending;
    pending.reserve(count);
    struct Drain
    {
        std::vector<std::future<J>>& requests;
        ~Drain()
        {
            for (auto& f : requests)
                if (f.valid()) f.wait();
        }
    } drain {pending};
    for (size_t i = 0; i < count; ++i)
    {
        std::packaged_task<J()> task([work, k = first + i] { return work(k); });
        auto result = task.get_future();
        asio::post(historyWorkers(), std::move(task));
        pending.emplace_back(std::move(result));
    }
    for (size_t i = 0; i < count; ++i)
        accept(first + i, pending[i].get());
}

J captureReceipts(Context& c, const J& block, const J& transactions, bool& bulkReceipts)
{
    evidence(transactions.is_array(), "Missing transaction list");
    auto count = transactions.size();
    if (count > 4096) fail(422, "Too many transactions", "block_limit");
    evidence(number(c.rpc("eth_getBlockTransactionCountByHash", J::array({block.at("hash")}))) == count,
             "Incomplete block transaction list");
    J receipts;
    if (bulkReceipts && count >= 4)
    {
        try
        {
            receipts = c.rpc("eth_getBlockReceipts", {quantity(block.at("number").get<uint64_t>())});
            evidence(receipts.is_array() && receipts.size() == count, "Incomplete block receipts");
        }
        catch (const Error& e)
        {
            // Unsupported methods and incompatible parameters apply to this
            // provider. An oversized response is specific to the current block.
            if (e.rpcCode == -32601 || e.rpcCode == -32602 || e.rpcCode == -32004)
                bulkReceipts = false;
            else if (e.code != "too_large")
                throw;
            receipts = nullptr;
        }
    }
    J txs = J::array();
    std::unordered_set<std::string> seen;
    size_t bytes = 0;
    for (size_t i = 0; i < count;)
    {
        const size_t n = c.parallelRpc && receipts.is_null() ? std::min<size_t>(4, count - i) : 1;
        batch(
            i,
            n,
            [&](size_t k) { return transaction(c, block, transactions[k], k, receipts); },
            [&](size_t, J tx)
            {
                evidence(seen.insert(tx.at("txHash").get<std::string>()).second, "Duplicate transaction in block");
                bytes += tx.at("data").get_ref<const std::string&>().size();
                if (bytes > blockBudget) fail(422, "Excessive input bytes", "block_limit");
                txs.push_back(std::move(tx));
            });
        i += n;
    }
    return txs;
}

void captureTraces(Context& c, const J& block, J& txs, bool heavy)
{
    size_t bytes = 0;
    for (size_t i = 0; i < txs.size();)
    {
        size_t n = 0;
        while (c.parallelRpc && !heavy && n < 4 && i + n < txs.size() && txs[i + n].at("gas") <= 35000)
            ++n;
        if (!n) n = 1;
        batch(
            i,
            n,
            [&](size_t k)
            {
                TraceBudget budget(n > 1 ? 8 : 32);
                return traceEvidence(c, block, txs.at(k), heavy);
            },
            [&](size_t k, J result)
            {
                auto& tx = txs[k];
                tx["rawOutput"] = std::move(result.at("raw"));
                bytes += tx.at("data").get_ref<const std::string&>().size() +
                         tx.at("rawOutput").get_ref<const std::string&>().size();
                if (bytes > blockBudget) fail(422, "Block exceeds decoded observation budget", "block_limit");
                auto& observations = tx["rows"] = J::array();
                for (const auto* key : {"frames", "accesses"})
                {
                    bool frame = key[0] == 'f';
                    for (const auto& item : result.at("tree").at(key))
                    {
                        auto body = item.dump();
                        bytes += body.size();
                        if (bytes > blockBudget) fail(422, "Block exceeds decoded observation budget", "block_limit");
                        J observation = {{"step", item.at("step")},
                                         {"kind", frame ? "call" : "access"},
                                         {"from", item.at("from")},
                                         {"to", item.at("to")}};
                        if (frame && item.at("success") == true && item.at("reverted") == false &&
                            !item.at("from").is_null() && !item.at("to").is_null())
                            observation["op"] = item.at("op");
                        observation["body"] = std::move(body);
                        observations.push_back(std::move(observation));
                    }
                }
            });
        i += n;
    }
}
} // namespace

void traceSelected(Context& c, const J& block, J& transaction, bool heavy)
{
    J one = J::array({std::move(transaction)});
    captureTraces(c, block, one, heavy);
    transaction = std::move(one[0]);
}

J captureBlock(Context& c, int64_t height, const J& parent, const J& expectedHash, bool heavy, bool& bulkReceipts)
{
    J raw, failure;
    try
    {
        raw = c.rpc("eth_getBlockByNumber", {quantity(height), true});
    }
    catch (const Error& e)
    {
        failure = diagnostic(e);
        raw = c.rpc("eth_getBlockByNumber", {quantity(height), false});
    }
    evidence(raw.is_object() && raw.contains("number") && number(raw.at("number")) == static_cast<uint64_t>(height) &&
                 raw.contains("timestamp") && raw.contains("hash") && hexData(raw.at("hash"), 32) &&
                 raw.contains("parentHash") && hexData(raw.at("parentHash"), 32),
             "Missing canonical block data");
    J block = {{"number", height},
               {"hash", lower(raw.at("hash").get<std::string>())},
               {"timestamp", number(raw.at("timestamp"))},
               {"parent", lower(raw.at("parentHash").get<std::string>())},
               {"receipts", false},
               {"failure", failure}};
    evidence(parent.is_null() || parent == block.at("parent"), "Block does not extend the indexed chain");
    if (!expectedHash.is_null() && block.at("hash") != expectedHash) fail(409, "Block changed during repair", "reorg");
    J txs = J::array();
    if (failure.is_null())
    {
        try
        {
            txs = captureReceipts(c, block, raw.at("transactions"), bulkReceipts);
            block["receipts"] = true;
            if (c.traceAddresses.empty() && !c.receiptsOnly) captureTraces(c, block, txs, heavy);
            if (c.reference)
            {
                auto other = c.reference("eth_getBlockByNumber", {quantity(height), false});
                const auto& hashes = other.at("transactions");
                evidence(number(other.at("number")) == static_cast<uint64_t>(height) &&
                             other.at("hash") == block.at("hash") && hashes.is_array() && hashes.size() == txs.size(),
                         "Control block disagrees");
                for (size_t i = 0; i < hashes.size(); ++i)
                    evidence(hexData(hashes[i], 32) && J(lower(hashes[i].get<std::string>())) == txs[i].at("txHash"),
                             "Control transaction order disagrees");
            }
        }
        catch (const Error& e)
        {
            if (e.code == "reorg") throw;
            block["failure"] = diagnostic(e);
        }
        catch (const J::exception&)
        {
            block["failure"] = {{"error", "incomplete_evidence"}, {"category", "evidence"}};
        }
        if (!block.at("failure").is_null())
            for (auto& tx : txs)
            {
                tx.erase("rows");
                tx["rawOutput"] = "0x";
            }
    }
    block["txs"] = std::move(txs);
    return block;
}
} // namespace dcn::contracts::execution
