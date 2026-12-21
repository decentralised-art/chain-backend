#include "history_internal.hpp"
#include "tx_internal.hpp"

namespace dcn::contracts::execution
{
namespace
{
J prepared(Context& c, const J& request)
{
    fields(request, {"chain_id", "intent_id", "block"});
    check(hexData(request.at("intent_id"), 32), "Invalid intent_id");
    const auto intent = tx::intent(c, request.at("intent_id").get<std::string>());
    if (intent.at("expires_at") <= tx::now()) fail(409, "Proposal has expired", "expired");
    const auto& t = intent.at("transaction");
    const auto tag = request.value("block", J("latest"));
    check(tag == "latest" || tag == "safe" || tag == "finalized" ||
              (tag.is_number_integer() && tag >= 0 && tag <= safeInteger),
          "Invalid block");
    tx::verifyChain(c);
    const auto block = header(c.rpc, tag);
    evidence(block.contains("baseFeePerGas"), "Missing fee context");
    const auto base = tx::rpcAmount(block.at("baseFeePerGas"));
    const auto& cap = t.at("max_fee_per_gas").get_ref<const std::string&>();
    const auto& priority = t.at("max_priority_fee_per_gas").get_ref<const std::string&>();
    if (tx::lessAmount(cap, base)) fail(409, "The base fee exceeds the proposal fee cap", "fee_context");
    const auto& from = t.at("from");
    const auto nonce = number(pinned(c.rpc, "eth_getTransactionCount", J::array({from}), block));
    if (nonce != t.at("nonce")) fail(409, "Proposal nonce differs from the selected state", "nonce_context");
    const auto balance = tx::rpcAmount(pinned(c.rpc, "eth_getBalance", J::array({from}), block));
    const auto cost = uintAddMul(t.at("value"), t.at("gas_limit"), cap);
    if (tx::lessAmount(balance, cost))
        fail(409, "Sender cannot cover value and the maximum fee at this block", "insufficient_funds");
    // Use the effective price for the selected block. The trace verifier checks
    // every fee-sensitive opcode against this same context.
    auto price = uintAddMul(base, priority);
    if (tx::lessAmount(cap, price)) price = cap;
    J call = {{"from", from},
              {"data", t.at("data")},
              {"nonce", quantity(nonce)},
              {"gas", uintQuantity(t.at("gas_limit"))},
              {"value", uintQuantity(t.at("value"))},
              {"gasPrice", uintQuantity(price)}};
    J predicted;
    if (!t.at("to").is_null())
    {
        call["to"] = t.at("to");
        const auto code = pinned(c.rpc, "eth_getCode", J::array({t.at("to")}), block);
        evidence(hexData(code), "Missing contract code");
        if (code == "0x") fail(409, "The selected contract has no code at this block", "no_code");
    }
    else
        predicted = createAddress(from, nonce);

    J assumptions = {{"sender", from},
                     {"value", t.at("value")},
                     {"balance", balance},
                     {"max_total_cost", cost},
                     {"nonce", nonce},
                     {"gas_limit", t.at("gas_limit")},
                     {"max_fee_per_gas", cap},
                     {"max_priority_fee_per_gas", priority},
                     {"base_fee_per_gas", base},
                     {"effective_gas_price", price},
                     {"context", "EIP-1559 at the selected block, without pending transactions or later changes"}};
    return {{"tx", std::move(call)},
            {"block", block},
            {"fragment", nullptr},
            {"intent_id", intent.at("id")},
            {"predicted", predicted},
            {"fees", {{"GASPRICE", price}, {"BASEFEE", base}}},
            {"assumptions", std::move(assumptions)}};
}
} // namespace

J simulate(Context& c, const J& request)
{
    const bool proposal = request.contains("intent_id");
    auto ctx = proposal ? prepared(c, request) : callContext(c, request);
    auto& call = ctx.at("tx");
    const auto& block = ctx.at("block");
    if (!call.contains("from")) call["from"] = "0x0000000000000000000000000000000000000000";
    J transaction = call;
    transaction["contractAddress"] = ctx.value("predicted", J(nullptr));
    auto evidenceResult = traceEvidence(c, block, transaction, false, call, ctx.value("fees", J(nullptr)));
    const auto& raw = evidenceResult.at("raw");
    const bool success = evidenceResult.at("success").get<bool>();
    if (success)
    {
        const auto expected = pinned(c.rpc, "eth_call", J::array({call}), block);
        evidence(hexData(expected) && J(lower(expected.get<std::string>())) == raw,
                 "Simulation output does not match the pinned call");
    }
    else
        ctx["fragment"] = nullptr;
    ensureBlock(c.rpc, block);
    if (!call.contains("to")) call["to"] = nullptr;
    auto result = callResult(c, ctx, raw);
    result["simulated"] = true;
    result["success"] = success;
    result["evidence_source"] = evidenceResult.at("evidence_source");
    result["gas_used"] = std::to_string(evidenceResult.at("gas").get<uint64_t>());
    result["frames"] = std::move(evidenceResult.at("tree").at("frames"));
    result["accesses"] = std::move(evidenceResult.at("tree").at("accesses"));
    result["mode"] = proposal ? "prepared" : "exploratory";
    if (proposal)
    {
        result["intent_id"] = ctx.at("intent_id");
        result["predicted_address"] = ctx.at("predicted");
        result["assumptions"] = ctx.at("assumptions");
    }
    else
    {
        result["assumptions"] = {{"sender", call.at("from")},
                                 {"value", uintDecimal(call.value("value", "0x0"))},
                                 {"gas_limit", uintDecimal(call.at("gas"))},
                                 {"context", "Hypothetical call. No proposed transaction or fee context."}};
    }
    return result;
}
} // namespace dcn::contracts::execution
