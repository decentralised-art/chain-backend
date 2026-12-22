#pragma once

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>

#include <nlohmann/json.hpp>

#include "evm.hpp"
#include "private_sqlite.hpp"

namespace dcn::loader
{
    // Cached code is used exclusively to reconstruct the in-process EVM.
    // The verified release manifest covers solc and every allowed imported source.
    class LocalPTCache final
    {
        static constexpr std::size_t MAX_ENTRY = 160 * 1024;
        std::filesystem::path file;
        std::string signing_key;

        static std::string mac(const std::string & key, const std::string & bytes)
        {
            const auto tag = crypto::hmacSha256(key, bytes);
            return evmc::hex(evmc::bytes_view{tag.data(), tag.size()});
        }

        static std::string read(const std::filesystem::path & path, std::size_t limit)
        {
            native::privateSQLiteFile(path, false);
            const auto size = std::filesystem::file_size(path);
            if(size > limit) return {};
            std::ifstream input(path, std::ios::binary);
            std::string value(size, '\0');
            if(!input.read(value.data(), static_cast<std::streamsize>(size))) return {};
            return value;
        }

    public:
        static std::optional<LocalPTCache> open(
            const std::string & version, const std::string & unit, const std::string & name, const std::string & source)
        {
            const auto dir = std::getenv("DCN_PT_CACHE_DIR");
            const auto inputs = std::getenv("DCN_PT_INPUT_ID");
            const auto profile = std::getenv("DCN_SERVICE_MODE");
            if(!dir || !inputs || !profile || std::string_view(profile) != "pt" || version.empty()
                || std::string_view(inputs).size() != 64 || !std::getenv("DCN_PT_BOOTSTRAP_SHA256")) return {};

            try
            {
                const std::filesystem::path root(dir);
                if(!root.is_absolute() || std::filesystem::canonical(root) != root) return {};
                const auto key = read(root / "key", 32);
                if(key.size() != 32) return {};
                const auto & settings = evm::SOLC_SETTINGS;
                const auto binding = nlohmann::json::array({"dcn-pt-local-v1", inputs, version, settings.evm_version,
                    settings.via_ir, settings.optimizer, settings.optimizer_runs, unit, name, source}).dump();
                LocalPTCache cache;
                cache.signing_key = mac(key, binding);
                // Fixed slots bound disk usage. A collision is a cache miss because
                // the entire input identity participates in authentication.
                cache.file = root / (mac(cache.signing_key, "slot").substr(0, 3) + ".ptc");
                return cache;
            }
            catch(const std::exception &) { return {}; }
        }

        std::optional<evm::CompiledContract> load() const
        {
            try
            {
                auto data = read(file, MAX_ENTRY);
                if(data.size() <= 64) return {};
                const auto tag = data.substr(0, 64);
                data.erase(0, 64);
                if(!crypto::equalConstantTime(tag, mac(signing_key, data))) return {};
                const auto obj = nlohmann::json::from_cbor(data);
                evm::CompiledContract compiled;
                compiled.creation_code = obj.at(0).get_binary();
                compiled.runtime_code = obj.at(1).get_binary();
                obj.at(2).get_to(compiled.sources);
                if(compiled.creation_code.empty() || compiled.runtime_code.empty()) return {};
                return compiled;
            }
            catch(const std::exception &) { return {}; }
        }

        void store(const evm::CompiledContract & code, const std::string & unit, const std::filesystem::path & pt) const
        {
            namespace fs = std::filesystem;
            fs::path tmp;
            try
            {
                // A source resolved from a mutable working directory must never
                // become reusable merely because solc used the same unit name.
                for(const auto & [path, hash] : code.sources)
                {
                    if(path == unit) continue;
                    const fs::path rel(path);
                    if(rel.is_absolute() || rel.extension() != ".sol" || rel.lexically_normal() != rel
                        || *rel.begin() == "..") return;
                    const auto src = pt / (path.starts_with("@openzeppelin/") ? "node_modules" : "contracts") / rel;
                    if(!fs::is_regular_file(fs::symlink_status(src))) return;
                    std::ifstream input(src, std::ios::binary);
                    if(!input) return;
                    const std::string body{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
                    if(chain::bytes32ToHex(chain::keccakString(body)) != hash) return;
                }
                const auto encoded = nlohmann::json::to_cbor(nlohmann::json::array({
                    nlohmann::json::binary(code.creation_code), nlohmann::json::binary(code.runtime_code), code.sources}));
                if(encoded.size() + 64 > MAX_ENTRY) return;
                const std::string data(encoded.begin(), encoded.end());
                const auto tag = mac(signing_key, data);
                const auto temp = file.parent_path() / ("pending-" + mac(signing_key, crypto::randomBytes(16)));
                native::privateSQLiteFile(temp, true);
                tmp = temp;
                std::ofstream output;
                output.exceptions(std::ios::failbit | std::ios::badbit);
                output.open(tmp, std::ios::binary);
                output << tag << data;
                output.close();
                fs::rename(tmp, file);
            }
            catch(const std::exception &)
            {
                std::error_code ec;
                if(!tmp.empty()) fs::remove(tmp, ec);
            }
        }
    };
}
