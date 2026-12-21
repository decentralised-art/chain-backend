#pragma once

#include "common.hpp"
#include "tx_abi.hpp"

namespace dcn::contracts
{
void rememberCompilation(Context&, const J& artifact);
uint64_t syncLedger(Context&);
J deployment(Context&, const std::string& target);
J assertCatalogue(Context&);
void assertCatalogueABI(Context&, const J& deployment, const J& block, const std::string& code);
J callContext(Context&, const J& body);
J callResult(Context&, const J& context, const J& raw);
std::string createAddress(const std::string& from, uint64_t nonce);

std::string uintDecimal(const std::string& hex);
std::string uintQuantity(const std::string& decimal);
std::string uintAddMul(const std::string& a, const std::string& b, const std::string& c = "1");
} // namespace dcn::contracts
