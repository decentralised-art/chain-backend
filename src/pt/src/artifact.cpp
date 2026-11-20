#include "artifact.hpp"

#include <algorithm>
#include <ranges>
#include <tuple>

#include "chain.hpp"

namespace dcn::pt
{
    namespace
    {
        constexpr int ARTIFACT_SCHEMA_VERSION = 2;

        bool validHash(const std::string & value)
        {
            if(value.size() != 66 || value[0] != '0' || value[1] != 'x') return false;
            return std::ranges::all_of(value.substr(2), [](const unsigned char c)
            {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
            });
        }

        // Checks that `value` is a well-formed bundle before its bytes are hashed.
        std::expected<ArtifactBundle, std::string> parseBundleJson(const nlohmann::json & value)
        {
            try
            {
                if(!value.is_object() || value.size() != 10
                   || value.at("schema_version").get<int>() != ARTIFACT_SCHEMA_VERSION)
                {
                    return std::unexpected("unsupported artifact schema");
                }

                ArtifactBundle bundle;
                const auto kind = parseEntityKind(value.at("entity_type").get<std::string>());
                if(!kind) return std::unexpected("invalid artifact entity type");
                bundle.kind = *kind;
                bundle.name = value.at("name").get<std::string>();
                bundle.definition = value.at("definition");
                bundle.sol_src = value.at("sol_src").get<std::string>();
                bundle.generated_solidity = value.at("generated_solidity").get<std::string>();

                const auto & compiler = value.at("compiler");
                if(!bundle.definition.is_object() || !compiler.is_object() || compiler.size() != 7
                   || !compiler.at("imports").is_array())
                {
                    return std::unexpected("artifact structure is invalid");
                }
                bundle.pt_revision = compiler.at("pt_revision").get<std::string>();
                bundle.solc_version = compiler.at("solc_version").get<std::string>();
                bundle.evm_version = compiler.at("evm_version").get<std::string>();
                bundle.optimizer = compiler.at("optimizer").get<bool>();
                bundle.optimizer_runs = compiler.at("optimizer_runs").get<std::uint32_t>();
                bundle.via_ir = compiler.at("via_ir").get<bool>();
                bundle.imports = compiler.at("imports").get<std::vector<std::string>>();

                const auto & bytecode = value.at("bytecode");
                if(!bytecode.is_object() || bytecode.size() != 2 || !value.at("dependencies").is_array())
                {
                    return std::unexpected("artifact structure is invalid");
                }
                bundle.creation_code_hash = bytecode.at("creation_hash").get<std::string>();
                bundle.runtime_code_hash = bytecode.at("runtime_hash").get<std::string>();
                bundle.metadata_hash = value.at("metadata_hash").get<std::string>();

                for(const auto & dependency : value.at("dependencies"))
                {
                    if(!dependency.is_object() || dependency.size() != 4)
                    {
                        return std::unexpected("artifact dependency structure is invalid");
                    }
                    const auto dependency_kind = parseEntityKind(dependency.at("entity_type").get<std::string>());
                    if(!dependency_kind) return std::unexpected("invalid artifact dependency type");
                    bundle.dependencies.push_back(ArtifactDependency{
                        .kind = *dependency_kind,
                        .name = dependency.at("name").get<std::string>(),
                        .content_hash = dependency.at("content_hash").get<std::string>(),
                        .execution_hash = dependency.at("execution_hash").get<std::string>()});
                }

                if(!isValidEntityName(bundle.name) || bundle.generated_solidity.empty() || !validHash(bundle.pt_revision)
                   || bundle.solc_version.empty() || bundle.evm_version.empty()
                   || !validHash(bundle.creation_code_hash) || !validHash(bundle.runtime_code_hash)
                   || !validHash(bundle.metadata_hash)
                   || bundle.metadata_hash != chain::bytes32ToHex(computeMetadataHash(bundle.kind, bundle.name)))
                {
                    return std::unexpected("artifact is missing required values");
                }
                if(bundle.kind == EntityKind::CONNECTOR && !bundle.sol_src.empty())
                {
                    return std::unexpected("connector artifact has source fragment");
                }
                if(bundle.kind != EntityKind::CONNECTOR && bundle.sol_src.empty())
                {
                    return std::unexpected("artifact source fragment is missing");
                }
                if(std::ranges::any_of(bundle.dependencies, [](const ArtifactDependency & dependency)
                {
                    return !isValidEntityName(dependency.name) || !validHash(dependency.content_hash)
                        || !validHash(dependency.execution_hash);
                }))
                {
                    return std::unexpected("artifact dependency is invalid");
                }
                if(!std::ranges::is_sorted(bundle.imports)
                   || std::ranges::adjacent_find(bundle.imports) != bundle.imports.end()
                   || !std::ranges::is_sorted(bundle.dependencies, {}, [](const ArtifactDependency & dependency)
                   {
                       return std::tuple{dependency.kind, dependency.name, dependency.content_hash};
                   })
                   || std::ranges::adjacent_find(
                       bundle.dependencies,
                       [](const ArtifactDependency & lhs, const ArtifactDependency & rhs)
                       {
                           return lhs.kind == rhs.kind && lhs.name == rhs.name;
                       }) != bundle.dependencies.end())
                {
                    return std::unexpected("artifact arrays are not canonical");
                }
                return bundle;
            }
            catch(const std::exception & error)
            {
                return std::unexpected(std::string("invalid artifact: ") + error.what());
            }
        }
    }

    std::expected<std::string, std::string> encodeArtifactBundle(const ArtifactBundle & bundle)
    {
        ArtifactBundle canonical = bundle;
        std::ranges::sort(canonical.imports);
        canonical.imports.erase(
            std::ranges::unique(canonical.imports).begin(), canonical.imports.end());
        std::ranges::sort(canonical.dependencies, {}, [](const ArtifactDependency & dependency)
        {
            return std::tuple{dependency.kind, dependency.name, dependency.content_hash};
        });

        nlohmann::json dependencies = nlohmann::json::array();
        for(const auto & dependency : canonical.dependencies)
        {
            dependencies.push_back({
                {"content_hash", dependency.content_hash},
                {"execution_hash", dependency.execution_hash},
                {"entity_type", std::string(entityKindName(dependency.kind))},
                {"name", dependency.name}});
        }

        nlohmann::json value{
            {"bytecode", {
                {"creation_hash", bundle.creation_code_hash},
                {"runtime_hash", bundle.runtime_code_hash}}},
            {"compiler", {
                {"evm_version", bundle.evm_version},
                {"imports", canonical.imports},
                {"optimizer", canonical.optimizer},
                {"optimizer_runs", canonical.optimizer_runs},
                {"pt_revision", canonical.pt_revision},
                {"solc_version", canonical.solc_version},
                {"via_ir", canonical.via_ir}}},
            {"definition", canonical.definition},
            {"dependencies", std::move(dependencies)},
            {"entity_type", std::string(entityKindName(canonical.kind))},
            {"generated_solidity", canonical.generated_solidity},
            {"metadata_hash", canonical.metadata_hash},
            {"name", canonical.name},
            {"schema_version", ARTIFACT_SCHEMA_VERSION},
            {"sol_src", canonical.sol_src}};

        const auto validated = parseBundleJson(value);
        if(!validated) return std::unexpected(validated.error());
        try
        {
            const std::string bytes = value.dump();
            if(bytes.size() > MAX_ARTIFACT_BYTES) return std::unexpected("artifact exceeds size limit");
            return bytes;
        }
        catch(const std::exception & error)
        {
            return std::unexpected(std::string("artifact is not valid UTF-8 JSON: ") + error.what());
        }
    }

    std::expected<ArtifactBundle, std::string> decodeArtifactBundle(const std::string & bytes)
    {
        if(bytes.empty() || bytes.size() > MAX_ARTIFACT_BYTES) return std::unexpected("invalid artifact size");
        const auto value = nlohmann::json::parse(bytes, nullptr, false);
        if(value.is_discarded()) return std::unexpected("invalid artifact JSON");
        auto bundle = parseBundleJson(value);
        if(!bundle) return std::unexpected(bundle.error());
        const auto canonical = encodeArtifactBundle(*bundle);
        if(!canonical || *canonical != bytes) return std::unexpected("artifact is not canonical");
        return bundle;
    }

    std::vector<std::string> artifactImports(const std::string_view source)
    {
        constexpr std::string_view keyword = "import";
        constexpr std::string_view whitespace = " \t\n\v\f\r";
        constexpr std::string_view quotes = "\"'";
        constexpr auto npos = std::string_view::npos;

        std::vector<std::string> imports;
        for(std::size_t pos = source.find(keyword); pos != npos; pos = source.find(keyword, pos))
        {
            pos += keyword.size();
            const std::size_t open = source.find_first_not_of(whitespace, pos);
            if(open == pos || open == npos || quotes.find(source[open]) == npos) continue;

            const std::size_t close = source.find_first_of(quotes, open + 1);
            if(close == npos || close == open + 1) continue;

            const std::size_t semicolon = source.find_first_not_of(whitespace, close + 1);
            if(semicolon == npos || source[semicolon] != ';') continue;

            imports.emplace_back(source.substr(open + 1, close - open - 1));
            pos = semicolon + 1;
        }
        std::ranges::sort(imports);
        imports.erase(std::ranges::unique(imports).begin(), imports.end());
        return imports;
    }

    std::string artifactSourcesRevision(
        const std::map<std::string, std::string> & sources,
        const std::string & own_unit)
    {
        std::string preimage;
        for(const auto & [unit, content_hash] : sources)
        {
            if(unit == own_unit) continue;
            preimage += unit;
            preimage.push_back('\0');
            preimage += content_hash;
            preimage.push_back('\0');
        }
        return chain::bytes32ToHex(chain::keccakString(preimage));
    }

    std::string artifactContentHash(const std::string & bytes)
    {
        return chain::bytes32ToHex(chain::keccakString(bytes));
    }
}
