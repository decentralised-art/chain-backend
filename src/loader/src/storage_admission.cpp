#include "storage_admission.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <fstream>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include "address.hpp"

namespace dcn::loader
{
    namespace
    {
        constexpr std::array<std::string_view, 3> DEFINITION_KINDS{"transformations", "conditions", "connectors"};

        // `<kind>/<name>.json` for a definition file, empty for any other file.
        std::filesystem::path _definitionKey(const std::filesystem::path & path)
        {
            const auto kind = path.parent_path().filename();
            if(path.extension() != ".json" || std::ranges::find(DEFINITION_KINDS, kind.string()) == DEFINITION_KINDS.end())
                return {};
            return kind / path.filename();
        }

        std::string _readAuthor(const std::filesystem::path & path)
        {
            std::ifstream input(path, std::ios::binary);
            const auto record = nlohmann::json::parse(input, nullptr, false);
            if(!record.is_object() || !record.contains("author") || !record["author"].is_string()) return {};
            const auto author = chain::addressFromHex(record["author"].get<std::string>());
            return author ? chain::addressToHex(*author) : std::string{};
        }
    }

    StorageAdmission & localStorageAdmission()
    {
        static StorageAdmission admission;
        return admission;
    }

    StorageAdmission::Lease::~Lease()
    {
        if(!_admission) return;
        if(_admitted_at)
        {
            const auto held = std::chrono::steady_clock::now() - _held_since;
            const Pacing pacing{.released_at = *_admitted_at + held, .held = held};
            _admission->_pacing.insert_or_assign(_author, pacing);
            if(!_client.empty()) _admission->_pacing.insert_or_assign(_client, pacing);
        }
        _admission->_active.clear();
    }

    void StorageAdmission::Lease::record(const std::filesystem::path & definition)
    {
        std::error_code error;
        StoredDefinition stored{.size = std::filesystem::file_size(definition, error), .author = _author};
        if(!error) stored.time = std::filesystem::last_write_time(definition, error);
        const auto key = _definitionKey(definition);
        if(error || key.empty())
        {
            _admission->_scanned_at.reset();
            return;
        }
        _admission->_definitions.insert_or_assign(key, std::move(stored));
    }

    std::expected<void, std::string> StorageAdmission::_scan(const std::filesystem::path & root)
    {
        std::uintmax_t other_bytes = 0;
        std::map<std::filesystem::path, StoredDefinition> definitions;
        // ponytail: synchronous stat walk of the entity directories, whose size limits.entities
        // bounds, at most once per `limits.rescan` and once at startup; move it to a worker
        // thread if that limit is raised far beyond 10k.
        const std::filesystem::recursive_directory_iterator end;
        for(const std::string_view kind : DEFINITION_KINDS)
        {
            const auto directory = root / kind;
            std::error_code error;
            // The entry the walk stood on when it failed; a directory that cannot be opened is
            // the entry being descended into.
            std::filesystem::path current = directory;
            // Nothing the server cannot read is its own: skipping it keeps one foreign entry
            // from failing every walk.
            for(auto it = std::filesystem::recursive_directory_iterator(
                    directory, std::filesystem::directory_options::skip_permission_denied, error);
                !error && it != end; it.increment(error))
            {
                current = it->path();
                // Build directories hold only in-flight compiler scratch, which is removed when
                // its compile finishes and cleared at startup.
                if(it.depth() == 0 && it->path().filename() == "build")
                {
                    it.disable_recursion_pending();
                    continue;
                }
                // Staged definitions are renamed or removed while the walk runs; skip any that vanish.
                std::error_code entry_error;
                if(!it->is_regular_file(entry_error)) continue;
                const auto size = it->file_size(entry_error);
                if(entry_error) continue;
                const auto & path = it->path();
                const auto key = it.depth() == 0 ? _definitionKey(path) : std::filesystem::path{};
                if(key.empty())
                {
                    other_bytes += size;
                    continue;
                }
                StoredDefinition stored{.size = size, .time = it->last_write_time(entry_error), .author = {}};
                if(entry_error) continue;
                const auto cached = _definitions.find(key);
                if(cached != _definitions.end() && cached->second.size == size && cached->second.time == stored.time)
                {
                    stored.author = cached->second.author;
                }
                else
                {
                    // A definition no author can be read from still counts toward every global
                    // budget; it is reported once per change rather than blocking all creation.
                    if(size <= MAX_LOCAL_DEFINITION_BYTES) stored.author = _readAuthor(path);
                    if(stored.author.empty())
                        spdlog::warn("Stored entity '{}' names no readable author; counted without one", path.string());
                }
                definitions.emplace(key, std::move(stored));
            }
            if(error && error != std::errc::no_such_file_or_directory)
                return std::unexpected(std::format("Cannot inspect local storage at '{}': {}", current.string(), error.message()));
        }
        _root = root;
        _definitions = std::move(definitions);
        _other_bytes = other_bytes;
        return {};
    }

    std::expected<void, std::string> StorageAdmission::scan(
        const std::filesystem::path & root, const std::chrono::steady_clock::time_point now)
    {
        if(_active.test_and_set()) return std::unexpected("Local entity creation is busy; retry later");
        try
        {
            auto scanned = _scan(std::filesystem::canonical(root));
            if(scanned) _scanned_at = now;
            _active.clear();
            return scanned;
        }
        catch(const std::exception & error)
        {
            _active.clear();
            return std::unexpected(std::format("Cannot inspect local storage: {}", error.what()));
        }
    }

    std::expected<std::unique_ptr<StorageAdmission::Lease>, pt::PTDeployError> StorageAdmission::acquire(
        const std::filesystem::path & root, const std::string & author, const std::string & client,
        const std::uintmax_t definition_bytes, const std::chrono::steady_clock::time_point now)
    {
        using Kind = pt::PTDeployError::Kind;
        auto lease = std::unique_ptr<Lease>(new Lease);
        if(_active.test_and_set())
        {
            return std::unexpected(pt::PTDeployError{.kind = Kind::STORAGE_BUSY, .retry_after = std::chrono::seconds(1)});
        }
        lease->_admission = this;

        const auto refuse = [](const Kind kind, const std::string_view reason)
        {
            spdlog::debug("Local entity creation refused: {}", reason);
            return std::unexpected(pt::PTDeployError{.kind = kind});
        };
        // Refusals that block every author are logged when they start, not per request.
        const auto refuse_all = [this](std::string reason)
        {
            if(reason != _global_refusal) spdlog::warn("Local entity creation refused: {}", reason);
            _global_refusal = std::move(reason);
            return std::unexpected(pt::PTDeployError{.kind = Kind::STORAGE_LIMIT});
        };
        // Storage the server cannot inspect is its own fault, not exhausted capacity.
        const auto fail = [](const std::string_view reason)
        {
            spdlog::error("Local entity creation failed: {}", reason);
            return std::unexpected(pt::PTDeployError{.kind = Kind::UNKNOWN});
        };
        try
        {
            if(definition_bytes > MAX_LOCAL_DEFINITION_BYTES)
                return refuse(Kind::DEFINITION_TOO_LARGE, "definition exceeds the size limit");
            const auto address = chain::addressFromHex(author);
            if(!address) return refuse(Kind::INVALID_INPUT, "invalid entity author");
            lease->_author = chain::addressToHex(*address);
            lease->_client = client;

            if(limits.interval > std::chrono::steady_clock::duration::zero())
            {
                const auto paced_until = [this](const Pacing & pacing)
                {
                    return pacing.released_at + std::max(limits.interval, pacing.held);
                };
                std::erase_if(_pacing, [&](const auto & entry) { return paced_until(entry.second) <= now; });
                auto until = now;
                for(const std::string * key : {&lease->_author, &lease->_client})
                {
                    const auto paced = key->empty() ? _pacing.end() : _pacing.find(*key);
                    if(paced != _pacing.end()) until = std::max(until, paced_until(paced->second));
                }
                if(until > now)
                {
                    spdlog::debug("Local entity creation refused: author {} or client {} is paced", lease->_author, client);
                    const auto wait = std::chrono::ceil<std::chrono::seconds>(until - now);
                    return std::unexpected(pt::PTDeployError{.kind = Kind::STORAGE_RATE_LIMITED, .retry_after = wait});
                }
            }

            const auto inventory_root = std::filesystem::canonical(root);
            const auto free = std::filesystem::space(inventory_root).available;
            if(free < limits.free_bytes || free - limits.free_bytes < LOCAL_WRITE_HEADROOM)
                return refuse_all("Insufficient free space for local entity creation");

            if(inventory_root != _root || !_scanned_at || now >= *_scanned_at + limits.rescan)
            {
                if(const auto scanned = _scan(inventory_root); !scanned) return fail(scanned.error());
                _scanned_at = now;
            }

            // ponytail: totals summed over the in-memory inventory per admission; keep running
            // totals if the entity limit is raised far beyond 10k.
            std::uintmax_t bytes = _other_bytes, author_entities = 0, author_bytes = 0;
            for(const auto & [_, stored] : _definitions)
            {
                bytes += stored.size;
                if(stored.author != lease->_author) continue;
                ++author_entities;
                author_bytes += stored.size;
            }
            if(_definitions.size() >= limits.entities)
                return refuse_all("Local entity count budget exhausted");
            if(bytes > limits.bytes || LOCAL_WRITE_HEADROOM > limits.bytes - bytes)
                return refuse_all("Local storage byte budget exhausted");
            if(author_entities >= limits.author_entities)
                return refuse(Kind::STORAGE_AUTHOR_QUOTA, "author entity count budget exhausted");
            if(author_bytes > limits.author_definition_bytes
                || definition_bytes > limits.author_definition_bytes - author_bytes)
                return refuse(Kind::STORAGE_AUTHOR_QUOTA, "author definition byte budget exhausted");

            if(!_global_refusal.empty())
            {
                spdlog::info("Local entity creation is available again");
                _global_refusal.clear();
            }
            lease->_admitted_at = now;
            lease->_held_since = std::chrono::steady_clock::now();
            return lease;
        }
        catch(const std::exception & error)
        {
            return fail(std::format("Cannot inspect local storage: {}", error.what()));
        }
    }
}
