#pragma once

#include <algorithm>
#include <atomic>
#include <memory>
#include <string_view>
#include <utility>

namespace dcn::contracts
{
// The six-worker executor owns the queue. Bound submissions before co_spawn,
// reserving the ordinary and monitoring capacity even under a full feed burst.
class EventAdmission final
{
    static constexpr int ordinaryLimit = 16, monitoringLimit = 20, feedLimit = 128;
    std::shared_ptr<std::atomic_int> ordinary = std::make_shared<std::atomic_int>(0);
    std::shared_ptr<std::atomic_int> feeds = std::make_shared<std::atomic_int>(0);

public:
    static bool isFeed(bool post, std::string_view path)
    {
        return !post && (path == "/events" || path == "/event-changes");
    }

    // The IO context can release outstanding coroutine frames after service shutdown.
    class Ticket final
    {
        friend class EventAdmission;
        std::shared_ptr<std::atomic_int> counter;
        explicit Ticket(std::shared_ptr<std::atomic_int> count) : counter(std::move(count)) {}

    public:
        Ticket() = default;
        Ticket(const Ticket&) = delete;
        Ticket(Ticket&&) noexcept = default;
        Ticket& operator=(Ticket other) noexcept
        {
            counter.swap(other.counter);
            return *this;
        }
        ~Ticket()
        {
            if (counter) counter->fetch_sub(1, std::memory_order_relaxed);
        }
        explicit operator bool() const noexcept { return static_cast<bool>(counter); }
    };

    [[nodiscard]] Ticket tryAcquire(bool feed, bool monitor = false) const
    {
        const auto& counter = feed ? feeds : ordinary;
        const int limit = feed ? feedLimit : monitor ? monitoringLimit : ordinaryLimit;
        int n = counter->load(std::memory_order_relaxed);
        while (n < limit)
            if (counter->compare_exchange_strong(n, n + 1, std::memory_order_relaxed)) return Ticket(counter);
        return {};
    }

    struct Snapshot
    {
        int active, eventOutstanding, eventBacklog, outstanding;
    };
    Snapshot snapshot() const
    {
        const int normal = ordinary->load(std::memory_order_relaxed);
        const int events = feeds->load(std::memory_order_relaxed);
        // Backlog counts feed reservations beyond the regular admission window,
        // not executor threads. Monitoring headroom belongs only to administrators.
        const int backlog = std::max(0, events - std::max(0, ordinaryLimit - normal));
        return {normal + events - backlog, events, backlog, normal + events};
    }
};
} // namespace dcn::contracts
