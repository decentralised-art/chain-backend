#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>

#include "error.hpp"

namespace dcn::loader
{
    inline constexpr std::uintmax_t MAX_LOCAL_DEFINITION_BYTES = 2 * 1024 * 1024;
    inline constexpr std::uintmax_t LOCAL_WRITE_HEADROOM = 16 * 1024 * 1024;

    struct StorageLimits
    {
        std::uintmax_t entities = 10000;
        std::uintmax_t author_entities = 256;
        std::uintmax_t bytes = 10ULL * 1024 * 1024 * 1024;
        std::uintmax_t author_definition_bytes = 64 * 1024 * 1024;
        std::uintmax_t free_bytes = 512 * 1024 * 1024;
        // Minimum time an author, and the client that asked, wait after their creation finishes
        // before the next one is admitted, and at least as long as that creation held the slot,
        // so no single author or client can keep everyone else out. Refused requests do not
        // count; zero disables pacing.
        std::chrono::steady_clock::duration interval = std::chrono::seconds(1);
        // How long the inventory of the entity directories is trusted before it is walked
        // again. Definitions saved through a lease are recorded immediately; the walk picks up
        // files changed by other means, such as an operator removing a definition.
        std::chrono::steady_clock::duration rescan = std::chrono::seconds(60);
    };

    // One local authoring operation at a time, including compilation and persistence.
    // Usage is read from disk, so restarts and failed publications cannot reset the budget.
    // Only the entity directories count: `bytes` budgets local definitions, never the
    // databases that chain ingestion grows next to them.
    class StorageAdmission
    {
    public:
        class Lease
        {
        public:
            ~Lease();
            Lease(const Lease &) = delete;
            Lease & operator=(const Lease &) = delete;
            // Accounts a definition this lease saved under `<root>/<kind>/<name>.json`.
            void record(const std::filesystem::path & definition);
        private:
            friend class StorageAdmission;
            Lease() = default;
            StorageAdmission * _admission = nullptr;
            std::string _author;
            std::string _client;
            // Set once admitted: the caller's clock at admission and the real one, which
            // measures how long the slot was held.
            std::optional<std::chrono::steady_clock::time_point> _admitted_at;
            std::chrono::steady_clock::time_point _held_since;
        };
        StorageLimits limits;
        // `client` is the key of whoever asked (see server::clientKey), paced like the author;
        // empty when no client asked. Refusals are STORAGE_BUSY, STORAGE_RATE_LIMITED (both
        // with `retry_after`), INVALID_INPUT, DEFINITION_TOO_LARGE, STORAGE_AUTHOR_QUOTA and
        // STORAGE_LIMIT; UNKNOWN when `root` cannot be inspected.
        std::expected<std::unique_ptr<Lease>, pt::PTDeployError> acquire(
            const std::filesystem::path & root, const std::string & author, const std::string & client,
            std::uintmax_t definition_bytes,
            std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());
        // Walks `root` ahead of the first admission, so no request pays for reading every definition.
        std::expected<void, std::string> scan(
            const std::filesystem::path & root,
            std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());
    private:
        struct Pacing
        {
            std::chrono::steady_clock::time_point released_at;
            std::chrono::steady_clock::duration held{};
        };
        struct StoredDefinition
        {
            std::uintmax_t size = 0;
            std::filesystem::file_time_type time{};
            // Empty when the stored definition names no readable author.
            std::string author;
        };
        std::expected<void, std::string> _scan(const std::filesystem::path & root);

        // The lease holder alone touches the state below.
        std::atomic_flag _active = ATOMIC_FLAG_INIT;
        // The last finished creation per author and per client while it still paces them. An
        // author key is a 0x-prefixed address and a client key an IP address, so they never meet.
        std::map<std::string, Pacing> _pacing;
        std::optional<std::chrono::steady_clock::time_point> _scanned_at;
        std::filesystem::path _root;
        // Keyed by `<kind>/<name>.json`.
        std::map<std::filesystem::path, StoredDefinition> _definitions;
        std::uintmax_t _other_bytes = 0;
        // The refusal that currently blocks every author; logged when it starts and ends.
        std::string _global_refusal;
    };

    StorageAdmission & localStorageAdmission();
}
