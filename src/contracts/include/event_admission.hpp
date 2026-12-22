#pragma once

#include "common.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <string_view>
#include <utility>

namespace dcn::contracts
{
class AdmissionSlots final
{
    std::shared_ptr<std::atomic_int> used = std::make_shared<std::atomic_int>(0);

public:
    // The IO context can release outstanding coroutine frames after service shutdown.
    class Ticket final
    {
        friend class AdmissionSlots;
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

    [[nodiscard]] Ticket tryAcquire(int limit) const
    {
        int n = count();
        while (n < limit)
            if (used->compare_exchange_weak(n, n + 1, std::memory_order_relaxed)) return Ticket(used);
        return {};
    }
    int count() const { return used->load(std::memory_order_relaxed); }
};

// The cache executor owns queued work. A reservation spans submission, queue
// time and execution. Capacity does not create threads or database connections.
class CachedReadAdmission final
{
    AdmissionSlots slots;
    const int limit;
    const std::chrono::milliseconds maxWait;
    std::atomic_int peak {0};
    std::atomic_uint64_t rejected {0}, expired {0};

    [[noreturn]] static void busy(const char* message, const char* code)
    {
        Error e(429, message, code);
        e.retryAfterSeconds = 1;
        throw e;
    }

public:
    CachedReadAdmission(int capacity, int queueMs) : limit(capacity), maxWait(queueMs) {}

    [[nodiscard]] AdmissionSlots::Ticket acquire()
    {
        auto slot = slots.tryAcquire(limit);
        if (!slot)
        {
            rejected.fetch_add(1, std::memory_order_relaxed);
            busy("Cached read queue full", "cache_queue_full");
        }
        const int depth = slots.count();
        int high = peak.load(std::memory_order_relaxed);
        while (high < depth && !peak.compare_exchange_weak(high, depth, std::memory_order_relaxed))
        {
        }
        return slot;
    }

    void checkWait(std::chrono::steady_clock::duration waited)
    {
        if (waited >= maxWait)
        {
            expired.fetch_add(1, std::memory_order_relaxed);
            busy("Cached read queue deadline exceeded", "cache_queue_expired");
        }
    }

    int outstanding() const { return slots.count(); }
    J snapshot() const
    {
        return {{"limit", limit},
                {"max_wait_ms", maxWait.count()},
                {"outstanding", outstanding()},
                {"peak", peak.load(std::memory_order_relaxed)},
                {"rejected", rejected.load(std::memory_order_relaxed)},
                {"expired", expired.load(std::memory_order_relaxed)}};
    }
};

// The six-worker executor owns the queue. Bound submissions before co_spawn,
// reserving the ordinary and monitoring capacity even under a full feed burst.
class EventAdmission final
{
    static constexpr int ordinaryLimit = 16, monitoringLimit = 20, feedLimit = 128;
    AdmissionSlots ordinary, feeds;

public:
    using Ticket = AdmissionSlots::Ticket;

    static bool isFeed(bool post, std::string_view path)
    {
        return !post && (path == "/events" || path == "/event-changes");
    }

    [[nodiscard]] Ticket tryAcquire(bool feed, bool monitor = false) const
    {
        if (feed) return feeds.tryAcquire(feedLimit);
        return ordinary.tryAcquire(monitor ? monitoringLimit : ordinaryLimit);
    }

    struct Snapshot
    {
        int active, eventOutstanding, eventBacklog, outstanding;
    };
    Snapshot snapshot() const
    {
        const int normal = ordinary.count();
        const int events = feeds.count();
        // Backlog counts feed reservations beyond the regular admission window,
        // not executor threads. Monitoring headroom belongs only to administrators.
        const int backlog = std::max(0, events - std::max(0, ordinaryLimit - normal));
        return {normal + events - backlog, events, backlog, normal + events};
    }
};
} // namespace dcn::contracts
