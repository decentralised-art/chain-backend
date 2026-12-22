#pragma once
#include <cstdint>
#include <functional>
#include <nlohmann/json.hpp>
#include <set>
#include <sqlite3.h>
#include <stdexcept>
#include <string>
namespace dcn::contracts
{
using J = nlohmann::json;
using Rpc = std::function<J(const std::string&, const J&)>;
struct Error : std::runtime_error
{
    int status;
    std::string code;
    int rpcCode;
    bool retryProvider = false;
    int retryAfterSeconds = 0;
    Error(int s, const std::string& msg, std::string k = "invalid_request", int r = 0)
        : std::runtime_error(msg), status(s), code(std::move(k)), rpcCode(r)
    {
    }
};
struct Context
{
    sqlite3* db = nullptr;
    sqlite3* metadataDb = nullptr;
    bool parallelRpc = false;
    int64_t chainId = 31337;
    Rpc rpc, reference;
    std::function<J(const std::string&, const J&)> callCode;
    bool relay = false, profileEnabled = false, receiptsOnly = false;
    std::string project, genesisHash;
    int64_t startBlock = 0;
    int confirmations = 0;
    uint64_t maxGas = 30000000, ttl = 900;
    std::set<std::string> allowlist;
    // Empty selects the full execution profile. Explicit empty lists are rejected.
    std::set<std::string> traceAddresses;
    int traceBatchSize = 8;
};
void check(bool, const std::string&, int code = 400);
[[noreturn]] void fail(int status, const std::string&, const std::string& code = "invalid_request");
std::string address(const std::string&);
std::string quantity(uint64_t);
uint64_t number(const J&);
std::string hashHex(const std::string&);
std::string lower(std::string);
extern thread_local int traceBudgetMiB;
bool compatibleHeadHeights(const Context&, uint64_t primary, uint64_t control);
J tip(Context&, uint64_t* commonHeight = nullptr);
std::string base64url(const std::string&);
std::string unbase64url(const std::string&);
J header(const Rpc&, const J& tag);
J pinned(const Rpc&, const std::string& method, J args, const J& block);
void atomic(sqlite3*, const std::function<void()>&);
void fields(const J&, std::initializer_list<std::string>);
void sql(sqlite3*, const std::string&, const J& parameters = J::array());
J rows(sqlite3*, const std::string&, const J& parameters = J::array());
J row(sqlite3*, const std::string&, const J& parameters = J::array());
J graph(Context&, const std::string&, const std::string&, const J&);
J history(Context&, const std::string&, const std::string&, const J&);
J transactions(Context&, const std::string&, const J&);
void initHistory(Context&);
void initGraph(Context&);
void initTransactions(Context&);
} // namespace dcn::contracts
