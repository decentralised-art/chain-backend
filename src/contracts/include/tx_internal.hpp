#pragma once

#include "tx.hpp"

#include <string_view>

namespace dcn::contracts::tx
{
constexpr size_t maxBytes = 131072;
std::string bytes(const J& value, size_t limit = maxBytes, bool allowEmpty = false);
std::string hex(std::string_view data);
std::string unhex(std::string_view data);
std::string bumped(const std::string& price);
std::string verifySigned(const J& expected, const std::string& raw);

std::string rpcAmount(const J& value);
bool lessAmount(const std::string& a, const std::string& b);
std::string digest(const J&);
std::string checkedHash(const J&);
std::string findKey(Context&, const std::string& key, const std::string& fingerprint = "");
int64_t now();
J intent(Context&, const std::string& id);
J status(Context&, const J& item);
J checkpoint(Context&);
void certify(Context&);
void bindHash(Context&, const std::string& id, const std::string& hash);
void anchor(Context&, const std::string& id, const J& block);
void store(Context&, const std::string& id, const std::string& state, const J& result = nullptr, bool retry = false);
int64_t claim(Context&, const std::string& id, const std::string& hash, int64_t retry);
void sameTransaction(const J& expected, const J& rpcTx);
uint64_t verifyChain(Context&, bool needTip = false, uint64_t* commonHeight = nullptr);
J observe(Context&, const J& item, const std::string& hash, uint64_t height);
} // namespace dcn::contracts::tx
