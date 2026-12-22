#pragma once

#include "unified.hpp"
#include "event_rpc.hpp"

#include <condition_variable>
#include <thread>

namespace dcn::contracts
{
// One writer owns the event cursor. Each HTTP reader uses a short WAL snapshot.
class EventService final
{
    const Settings& settings;
    Stats& stats;
    Database db;
    Context source;
    EventRpcPool providers;
    std::mutex writer, health;
    std::condition_variable_any wake;
    J state;
    std::jthread worker;

    J step(int64_t blocks);
    void poll(std::stop_token token);
    void report(const std::string& code, bool more);

public:
    EventService(const Settings&, Stats&);
    ~EventService();
    J run(bool post, const std::string& path, const J& params);
    J snapshot();
};
} // namespace dcn::contracts
