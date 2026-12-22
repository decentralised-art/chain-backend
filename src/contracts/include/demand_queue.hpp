#pragma once

#include "common.hpp"
#include "crypto.hpp"
#include "demand_owner.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <vector>

namespace dcn::contracts
{
// Distinct credentials can share a client quota without sharing private jobs.
class DemandQueue final
{
    friend class DemandHandoff;
    using Clock = std::chrono::steady_clock;
    static constexpr size_t globalLimit = 32, clientLimit = 8;
    static constexpr size_t retainedLimit = 128, bytesLimit = 16 * 1024 * 1024;
    static constexpr auto retention = std::chrono::minutes(5);

public:
    class Job final
    {
        friend class DemandQueue;
        friend class DemandHandoff;
        Job(const DemandOwner& credential, const std::string& account, const std::string& restoredId)
            : owner(credential), retain(true), client(account), id(restoredId), result(completion.get_future().share())
        {
        }
        const DemandOwner owner;
        const std::string canonical;
        bool retain;
        bool cancelled = false;
        std::promise<std::string> completion;
        Clock::time_point expires;
        size_t bytes = 0;

    public:
        const std::string client, id;
        const std::shared_future<std::string> result;
        std::atomic<bool> running {false};

        Job(const DemandOwner& credential, std::string account, std::string key, bool detached, const std::string& restoredId = {})
            : owner(credential)
            , canonical(std::move(key))
            , retain(detached)
            , client(std::move(account))
            , id(restoredId.empty() ? base64url(crypto::randomBytes(18)) : restoredId)
            , result(completion.get_future().share())
        {
        }
        const DemandOwner& credential() const { return owner; }
        bool ready() const { return result.wait_for(std::chrono::seconds::zero()) == std::future_status::ready; }
        J pending() const
        {
            return {{"job_id", id}, {"state", running.load() ? "running" : "queued"}, {"retry_after_seconds", 1}};
        }
    };
    struct Admission
    {
        std::shared_ptr<Job> job;
        bool launch;
    };
    Admission admit(const DemandOwner& owner,
                    const std::string& client,
                    const std::string& canonical,
                    bool detached,
                    const std::string& restoredId = {})
    {
        std::lock_guard lock(mutex);
        prune(Clock::now());
        size_t outstanding = 0;
        for (auto& job : active)
        {
            if (!job->cancelled && job->owner == owner && job->canonical == canonical)
            {
                if (detached) job->retain = true;
                ++coalesced;
                return {job, false};
            }
            if (job->client == client) ++outstanding;
        }
        if (active.size() >= globalLimit || outstanding >= clientLimit)
        {
            ++rejected;
            fail(429, "On-demand queue full", "demand_queue_full");
        }
        auto job = std::make_shared<Job>(owner, client, canonical, detached, restoredId);
        active.push_back(job);
        return {std::move(job), true};
    }
    void markCancelled(const DemandOwner& owner, const std::string& id)
    {
        std::lock_guard lock(mutex);
        for (auto& job : active)
            if (job->owner == owner && job->id == id) job->cancelled = true;
    }
    // A caller waiting in automatic mode can join a synchronous job. Publish
    // its ID only if finish() has not already discarded the polling record.
    bool detachIfSlow(const std::shared_ptr<Job>& job, Clock::duration waited)
    {
        if (waited < std::chrono::seconds(20)) return false;
        std::lock_guard lock(mutex);
        if (job->ready()) return false;
        job->retain = true;
        return true;
    }
    void finish(const std::shared_ptr<Job>& job,
                std::string data,
                std::exception_ptr error = nullptr,
                bool accepted = true,
                Clock::time_point now = Clock::now())
    {
        std::lock_guard lock(mutex);
        std::erase(active, job);
        job->bytes = data.size();
        if (error)
            job->completion.set_exception(error);
        else
            job->completion.set_value(std::move(data));
        if (accepted && job->retain)
        {
            job->expires = now + retention;
            completed.push_back(job);
            storedBytes += job->bytes;
        }
        prune(now);
    }
    std::shared_ptr<Job> find(const DemandOwner& owner, const std::string& id, Clock::time_point now = Clock::now())
    {
        std::lock_guard lock(mutex);
        prune(now);
        for (const auto& job : active)
            if (job->owner == owner && job->id == id && job->retain) return job;
        for (const auto& job : completed)
            if (job->owner == owner && job->id == id) return job;
        fail(404, "Unknown or expired demand job", "job_not_found");
    }
    J snapshot()
    {
        std::lock_guard lock(mutex);
        prune(Clock::now());
        return {{"outstanding", active.size()},
                {"running", std::ranges::count_if(active, [](const auto& j) { return j->running.load(); })},
                {"max_active", globalLimit},
                {"max_per_client", clientLimit},
                {"coalesced", coalesced},
                {"rejected", rejected},
                {"retained", completed.size()},
                {"retained_bytes", storedBytes}};
    }

private:
    void prune(Clock::time_point now)
    {
        while (!completed.empty() &&
               (completed.front()->expires <= now || completed.size() > retainedLimit || storedBytes > bytesLimit))
        {
            storedBytes -= completed.front()->bytes;
            completed.pop_front();
        }
    }
    std::mutex mutex;
    std::vector<std::shared_ptr<Job>> active;
    std::deque<std::shared_ptr<Job>> completed;
    size_t storedBytes = 0;
    uint64_t coalesced = 0, rejected = 0;
};
} // namespace dcn::contracts
