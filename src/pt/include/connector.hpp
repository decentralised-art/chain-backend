#pragma once
#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "absl_containers.hpp"

#include "connector.pb.h"

#include "parser.hpp"
#include "chain.hpp"
#include "artifact.hpp"

namespace dcn::pt
{
    /// A connector dependency: its kind and the name it is registered under.
    using DependencyKey = std::pair<EntityKind, std::string>;
    using DependencyAddresses = std::map<DependencyKey, chain::Address>;

    /// The largest depth a connector has, ConnectorLayout.MAX_DEPTH: connectors nest at most
    /// MAX_CONNECTOR_DEPTH + 1 levels, and a walk from a root meets connectors at most this many
    /// levels below it. Transformations and conditions sit one level below their connector.
    constexpr unsigned MAX_CONNECTOR_DEPTH = 255;

    /// A connector definition as RegistryBase.publishConnector takes it; ConnectorBase documents the
    /// byte layout. Dependency i of `bytes` is registered under `dependency_names[i]`.
    struct ConnectorDefinition
    {
        std::vector<std::uint8_t> bytes;
        std::vector<std::string> dependency_names;
    };
}

namespace dcn
{
    template <typename H>
    inline H AbslHashValue(H h, const TransformationDef & td)
    {
        h = H::combine(std::move(h), td.name());
        for(const int32_t & arg : td.args())
        {
            h = H::combine(std::move(h), arg);
        }
        return h;
    }

    template <typename H>
    inline H AbslHashValue(H h, const Dimension & d)
    {
        h = H::combine(std::move(h), d.composite());

        std::vector<std::pair<std::string, std::string>> sorted_bindings;
        sorted_bindings.reserve(static_cast<std::size_t>(d.bindings_size()));
        for(const auto & [slot, composite] : d.bindings())
        {
            sorted_bindings.emplace_back(slot, composite);
        }
        std::ranges::sort(sorted_bindings, [](const auto & lhs, const auto & rhs)
        {
            return lhs.first < rhs.first;
        });

        for(const auto & [slot, composite] : sorted_bindings)
        {
            h = H::combine(std::move(h), slot, composite);
        }

        for(const TransformationDef & t : d.transformations())
        {
            h = H::combine(std::move(h), t);
        }
        return h;
    }

    template <typename H>
    inline H AbslHashValue(H h, const Connector & p)
    {
        h = H::combine(std::move(h), p.name());

        for(const Dimension & d : p.dimensions())
        {
            h = H::combine(std::move(h), d);
        }

        h = H::combine(std::move(h), p.condition_name());
        for(const auto & arg : p.condition_args())
        {
            h = H::combine(std::move(h), arg);
        }
        return h;
    }

    /// Validates `connector` against the protocol's limits. A connector has no source of its own:
    /// it is a clone of the shared ConnectorBase.
    parse::Result<void> validateConnector(const Connector & connector);

    /// Every entity `connector` depends on, in definition order: by kind, then by name.
    std::set<pt::DependencyKey> connectorDependencies(const Connector & connector);

    /// Resolves one connector's scalar metadata from the already resolved versions of its children.
    parse::Result<chain::ResolvedScalarEntries> resolveConnectorScalars(
        const Connector & connector,
        const absl::flat_hash_map<std::string, std::shared_ptr<const chain::ResolvedScalarEntries>> & dependencies);

    /// The canonical definition of `connector`, naming each dependency by its address in `addresses`.
    parse::Result<pt::ConnectorDefinition> encodeConnectorDefinition(
        const Connector & connector, const pt::DependencyAddresses & addresses);
}

namespace dcn::parse
{
    template<>
    Result<json> parseToJson(TransformationDef transform_def, use_json_t);

    template<>
    Result<TransformationDef> parseFromJson(json json_obj, use_json_t);

    template<>
    Result<json> parseToJson(Dimension dimension, use_json_t);

    template<>
    Result<Dimension> parseFromJson(json json_obj, use_json_t);

    template<>
    Result<std::string> parseToJson(Dimension dimension, use_protobuf_t);

    template<>
    Result<Dimension> parseFromJson(std::string json_str, use_protobuf_t);

    template<>
    Result<json> parseToJson(Connector connector, use_json_t);

    template<>
    Result<Connector> parseFromJson(json json_obj, use_json_t);

    template<>
    Result<std::string> parseToJson(Connector connector, use_protobuf_t);

    template<>
    Result<Connector> parseFromJson(std::string json_str, use_protobuf_t);

    template<>
    Result<json> parseToJson(ConnectorRecord connector_record, use_json_t);

    template<>
    Result<std::string> parseToJson(ConnectorRecord connector_record, use_protobuf_t);

    template<>
    Result<ConnectorRecord> parseFromJson(json json_obj, use_json_t);

    template<>
    Result<ConnectorRecord> parseFromJson(std::string json_str, use_protobuf_t);
}
