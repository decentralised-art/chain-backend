#pragma once

#include "history.hpp"

namespace dcn::contracts::execution
{
constexpr int64_t safeInteger = 9007199254740991;
constexpr size_t blockBudget = 32 * 1024 * 1024;

bool hexData(const J& value, size_t bytes = std::string::npos);
void evidence(bool ok, const char* message);
void ensureBlock(const Rpc& rpc, const J& block);
J diagnostic(const Error& error);
J captureBlock(Context&, int64_t height, const J& parent, const J& expectedHash, bool heavy, bool& bulkReceipts);
J traceEvidence(
    Context&, const J& block, const J& transaction, bool heavy, const J& call = nullptr, const J& fees = nullptr);
J stored(Context&, int64_t height);
void traceSelected(Context&, const J& block, J& transaction, bool heavy);
J readPage(Context&, const std::string& path, const J& request, int64_t last, const J& coverage);
int64_t numeric(const J&, const std::string& field, int64_t fallback);
J simulate(Context&, const J& request);
} // namespace dcn::contracts::execution
