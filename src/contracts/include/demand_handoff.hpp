#pragma once

#include "demand_queue.hpp"
#include "private_sqlite.hpp"

#include <filesystem>
#include <fstream>

namespace dcn::contracts
{
// A shutdown handoff contains only completed results that were already pollable.
// Bind each one to the credential, its current scope, project, chain and database
// generation. Neither the credential nor the original request is persisted.
class DemandHandoff final
{
    using Clock = DemandQueue::Clock;
    using Wall = std::chrono::system_clock;
    using Millis = std::chrono::milliseconds;
    using Job = DemandQueue::Job;
    static constexpr size_t fileLimit = 2 * DemandQueue::bytesLimit + 1024 * 1024;

    static std::string tag(const std::string& binding, const J& grant, const J& entry)
    {
        const auto data = J::array({"dcn-demand-v1", binding, grant.at("client"), grant.at("scopes"), entry}).dump();
        const auto mac = crypto::hmacSha256(grant.at("key").get_ref<const std::string&>(), data);
        return base64url(std::string(mac.begin(), mac.end()));
    }
    static J result(const Job& job)
    {
        try
        {
            return {{"data", job.result.get()}};
        }
        catch (const Error& e)
        {
            return {{"status", e.status}, {"code", e.code}, {"message", e.what()}, {"retry", e.retryAfterSeconds}};
        }
        catch (...)
        {
            return {{"status", 500}, {"code", "internal_error"}, {"message", "Contracts request failed"}, {"retry", 0}};
        }
    }

    const std::filesystem::path file;
    const std::string binding;
    const J& grants;

public:
    DemandHandoff(std::filesystem::path path,
                  const std::string& project,
                  int64_t chain,
                  const std::string& database,
                  const J& credentials)
        : file(std::move(path)), binding(J::array({project, chain, database}).dump()), grants(credentials)
    {
        namespace fs = std::filesystem;
        const auto parent = file.parent_path();
        check(file.is_absolute() && file.filename() == "demand-handoff.json" && fs::canonical(parent) == parent &&
                  (fs::status(parent).permissions() & (fs::perms::group_all | fs::perms::others_all)) ==
                      fs::perms::none,
              "Use a private service directory for demand handoff");
    }

    void save(DemandQueue& queue, Clock::time_point now = Clock::now(), Wall::time_point wall = Wall::now()) const
    {
        namespace fs = std::filesystem;
        std::lock_guard lock(queue.mutex);
        queue.prune(now);
        check(queue.active.empty(), "Drain active demand jobs before handoff");
        if (queue.completed.empty()) return;
        const auto epoch = std::chrono::duration_cast<Millis>(wall.time_since_epoch()).count();
        J jobs = J::array();
        for (const auto& job : queue.completed)
        {
            // Managed completions are restored exclusively from the durable journal.
            if (job->owner.managed()) continue;
            J entry = result(*job);
            entry["id"] = job->id;
            entry["owner"] = job->owner.grant;
            entry["expires"] = epoch + std::chrono::duration_cast<Millis>(job->expires - now).count();
            entry["tag"] = tag(binding, grants.at(job->owner.grant), entry);
            jobs.push_back(std::move(entry));
        }
        if (jobs.empty()) return;
        const auto bytes = J {{"version", 1}, {"jobs", std::move(jobs)}}.dump();
        check(bytes.size() <= fileLimit, "Demand handoff too large");
        const auto tmp = file.parent_path() / ("handoff-" + base64url(crypto::randomBytes(18)));
        native::privateSQLiteFile(tmp, true);
        try
        {
            std::ofstream out;
            out.exceptions(std::ios::badbit | std::ios::failbit);
            out.open(tmp, std::ios::binary);
            out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            out.close();
            check(!fs::exists(fs::symlink_status(file)), "Unexpected demand handoff");
            fs::rename(tmp, file);
        }
        catch (...)
        {
            std::error_code ec;
            fs::remove(tmp, ec);
            throw;
        }
    }

    void consume(DemandQueue& queue, Clock::time_point now = Clock::now(), Wall::time_point wall = Wall::now()) const
    {
        namespace fs = std::filesystem;
        if (!fs::exists(fs::symlink_status(file))) return;
        native::privateSQLiteFile(file, false);
        check(fs::file_size(file) <= fileLimit, "Demand handoff too large");
        std::ifstream input(file, std::ios::binary);
        auto state = J::parse(input,
                              [](int depth, J::parse_event_t, J&)
                              {
                                  check(depth <= 4, "Invalid demand handoff depth");
                                  return true;
                              });
        const auto& jobs = state.at("jobs");
        check(state.at("version") == 1 && jobs.is_array() && jobs.size() <= DemandQueue::retainedLimit,
              "Invalid demand handoff");
        const auto epoch = std::chrono::duration_cast<Millis>(wall.time_since_epoch()).count();
        const auto ttl = std::chrono::duration_cast<Millis>(DemandQueue::retention).count();
        std::deque<std::shared_ptr<Job>> restored;
        size_t bytes = 0;
        std::set<std::string> ids;
        for (auto entry : jobs)
        {
            const auto signature = entry.at("tag").get<std::string>();
            entry.erase("tag");
            const auto owner = entry.at("owner").get<size_t>();
            if (owner >= grants.size()) continue;
            const auto& grant = grants.at(owner);
            if (!crypto::equalConstantTime(signature, tag(binding, grant, entry))) continue;
            const auto expires = entry.at("expires").get<int64_t>();
            if (expires <= epoch || expires > epoch + ttl) continue;
            const auto id = entry.at("id").get<std::string>();
            check(ids.insert(id).second, "Duplicate demand job");
            auto job = std::shared_ptr<Job>(new Job(owner, grant.at("client").get<std::string>(), id));
            job->expires = now + Millis(expires - epoch);
            if (entry.contains("data"))
            {
                auto data = entry.at("data").get<std::string>();
                bytes += job->bytes = data.size();
                check(bytes <= DemandQueue::bytesLimit, "Excess demand handoff bytes");
                job->completion.set_value(std::move(data));
            }
            else
            {
                Error error(entry.at("status").get<int>(),
                            entry.at("message").get<std::string>(),
                            entry.at("code").get<std::string>());
                error.retryAfterSeconds = entry.at("retry").get<int>();
                job->completion.set_exception(std::make_exception_ptr(error));
            }
            restored.push_back(std::move(job));
        }
        std::lock_guard lock(queue.mutex);
        check(queue.active.empty() && queue.completed.empty(), "Restore demand jobs only on startup");
        check(fs::remove(file), "Cannot consume demand handoff");
        queue.completed.swap(restored);
        queue.storedBytes = bytes;
    }
};
} // namespace dcn::contracts
