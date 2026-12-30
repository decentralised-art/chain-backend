#include <algorithm>
#include <cstring>
#include <format>
#include <limits>
#include <ranges>
#include <set>
#include <vector>

#include "connector.hpp"
#include "publication.hpp"
#include "solidity_identifier.hpp"

namespace dcn
{
    namespace
    {
        constexpr std::uint8_t NO_DEPENDENCY = 0xFF;
        constexpr std::size_t MAX_U8 = std::numeric_limits<std::uint8_t>::max();
        constexpr std::size_t MAX_U16 = std::numeric_limits<std::uint16_t>::max();

        void appendBigEndian(std::vector<std::uint8_t> & out, const std::uint64_t value, const std::size_t width)
        {
            for(std::size_t i = width; i > 0; --i) out.push_back(static_cast<std::uint8_t>(value >> (8 * (i - 1))));
        }

        // Fewest bytes, one to four, that hold every value.
        std::size_t fieldWidth(const std::uint32_t value)
        {
            if(value > 0xFFFFFF) return 4;
            if(value > 0xFFFF) return 3;
            if(value > 0xFF) return 2;
            return 1;
        }

        // The definition with each dependency's address from `address_of`, which returns nullopt
        // for an unknown dependency.
        template<class AddressOf>
        parse::Result<pt::ConnectorDefinition> encodeDefinition(const Connector & connector, AddressOf address_of)
        {
            const auto validated = validateConnector(connector);
            if(!validated) return std::unexpected(validated.error());
            const auto invalid = [](std::string message) -> parse::Result<pt::ConnectorDefinition>
            {
                return std::unexpected(parse::ParseError{parse::ParseError::Kind::INVALID_VALUE, std::move(message)});
            };

            const std::set<pt::DependencyKey> required = connectorDependencies(connector);
            std::map<pt::DependencyKey, std::uint8_t> index;
            pt::ConnectorDefinition out;
            out.bytes.push_back(static_cast<std::uint8_t>(required.size()));
            for(const pt::DependencyKey & key : required)
            {
                const std::optional<chain::Address> address = address_of(key);
                if(!address) return invalid(std::format("Connector dependency '{}' has no address", key.second));
                index.emplace(key, static_cast<std::uint8_t>(out.dependency_names.size()));
                out.bytes.push_back(static_cast<std::uint8_t>(key.first));
                out.bytes.insert(out.bytes.end(), address->bytes, address->bytes + 20);
                out.dependency_names.push_back(key.second);
            }

            if(connector.condition_name().empty())
            {
                out.bytes.push_back(NO_DEPENDENCY);
                out.bytes.push_back(0);
            }
            else
            {
                out.bytes.push_back(index.at({pt::EntityKind::CONDITION, connector.condition_name()}));
                out.bytes.push_back(static_cast<std::uint8_t>(connector.condition_args_size()));
                for(const std::int32_t arg : connector.condition_args()) appendBigEndian(out.bytes, static_cast<std::uint32_t>(arg), 4);
            }

            out.bytes.push_back(static_cast<std::uint8_t>(connector.dimensions_size()));
            for(const Dimension & dimension : connector.dimensions())
            {
                out.bytes.push_back(dimension.composite().empty()
                    ? NO_DEPENDENCY : index.at({pt::EntityKind::CONNECTOR, dimension.composite()}));
                out.bytes.push_back(static_cast<std::uint8_t>(dimension.transformations_size()));
                for(const TransformationDef & operation : dimension.transformations())
                {
                    out.bytes.push_back(index.at({pt::EntityKind::TRANSFORMATION, operation.name()}));
                    out.bytes.push_back(static_cast<std::uint8_t>(operation.args_size()));
                    for(const std::int32_t arg : operation.args()) appendBigEndian(out.bytes, static_cast<std::uint32_t>(arg), 4);
                }
                std::map<std::uint32_t, std::string> bindings;
                for(const auto & [slot, name] : dimension.bindings()) bindings.emplace(*parse::parseUint32Decimal(slot), name);
                out.bytes.push_back(static_cast<std::uint8_t>(bindings.size()));
                for(const auto & [slot, name] : bindings)
                {
                    appendBigEndian(out.bytes, slot, 2);
                    out.bytes.push_back(index.at({pt::EntityKind::CONNECTOR, name}));
                }
            }

            std::map<std::uint32_t, RunningInstance> running_instances;
            for(const auto & [position, ri] : connector.static_ri()) running_instances.emplace(position, ri);
            std::size_t position_width = 1, start_width = 1, shift_width = 1;
            for(const auto & [position, ri] : running_instances)
            {
                position_width = std::max(position_width, fieldWidth(position));
                start_width = std::max(start_width, fieldWidth(ri.start_point()));
                shift_width = std::max(shift_width, fieldWidth(ri.transformation_shift()));
            }
            appendBigEndian(out.bytes, running_instances.size(), 2);
            out.bytes.push_back(static_cast<std::uint8_t>((position_width - 1) | (start_width - 1) << 2 | (shift_width - 1) << 4));
            for(const auto & [position, ri] : running_instances)
            {
                appendBigEndian(out.bytes, position, position_width);
                appendBigEndian(out.bytes, ri.start_point(), start_width);
                appendBigEndian(out.bytes, ri.transformation_shift(), shift_width);
            }

            // The clone args hold the header, the dimension offsets, the name, the definition and
            // at least a two-byte label count and one label: ConnectorBase refuses past MAX_CLONE_ARGS.
            const std::size_t least_args = pt::CLONE_HEADER + 2 * static_cast<std::size_t>(connector.dimensions_size())
                + connector.name().size() + out.bytes.size() + 2 + 32;
            if(least_args > pt::MAX_CLONE_ARGS)
            {
                return invalid(std::format("Connector definition is too large: its clone needs at least {} bytes of args, at most {} fit",
                    least_args, pt::MAX_CLONE_ARGS));
            }
            return out;
        }
    }

    std::set<pt::DependencyKey> connectorDependencies(const Connector & connector)
    {
        std::set<pt::DependencyKey> required;
        for(const Dimension & dimension : connector.dimensions())
        {
            for(const TransformationDef & operation : dimension.transformations())
                required.emplace(pt::EntityKind::TRANSFORMATION, operation.name());
            if(!dimension.composite().empty()) required.emplace(pt::EntityKind::CONNECTOR, dimension.composite());
            for(const auto & [slot, name] : dimension.bindings()) required.emplace(pt::EntityKind::CONNECTOR, name);
        }
        if(!connector.condition_name().empty()) required.emplace(pt::EntityKind::CONDITION, connector.condition_name());
        return required;
    }

    parse::Result<chain::ResolvedScalarEntries> resolveConnectorScalars(
        const Connector & connector,
        const absl::flat_hash_map<std::string, std::shared_ptr<const chain::ResolvedScalarEntries>> & dependencies)
    {
        const auto invalid = [&connector](std::string message)
        {
            return std::unexpected(parse::ParseError{parse::ParseError::Kind::INVALID_VALUE,
                std::format("Connector '{}': {}", connector.name(), message)});
        };
        const auto entries = [&dependencies](const std::string & name) -> const chain::ResolvedScalarEntries *
        {
            const auto found = dependencies.find(name);
            if(found == dependencies.end() || !found->second || found->second->hash_entries.empty()
               || found->second->hash_entries.size() != found->second->display_entries.size()
               || found->second->hash_entries.size() > std::numeric_limits<std::uint32_t>::max()) return nullptr;
            return found->second.get();
        };
        chain::ResolvedScalarEntries out;
        for(int dim = 0; dim < connector.dimensions_size(); ++dim)
        {
            const Dimension & dimension = connector.dimensions(dim);
            if(dimension.composite().empty())
            {
                if(!dimension.bindings().empty()) return invalid("bindings require a composite dimension");
                const auto path = chain::dimPathHash(static_cast<std::uint32_t>(dim));
                out.hash_entries.push_back({chain::keccakString(connector.name()), path});
                out.display_entries.push_back({connector.name(), path, static_cast<std::uint32_t>(dim)});
                continue;
            }
            const auto * child = entries(dimension.composite());
            if(!child) return invalid(std::format("invalid scalar entries for '{}'", dimension.composite()));
            std::map<std::uint32_t, const chain::ResolvedScalarEntries *> bindings;
            for(const auto & [slot, name] : dimension.bindings())
            {
                const auto id = parse::parseUint32Decimal(slot);
                const auto * replacement = entries(name);
                if(!id || *id >= child->hash_entries.size() || name.empty() || !replacement
                   || !bindings.emplace(*id, replacement).second)
                    return invalid(std::format("invalid binding at slot '{}'", slot));
            }
            for(std::size_t slot = 0; slot < child->hash_entries.size(); ++slot)
            {
                const auto bound = bindings.find(static_cast<std::uint32_t>(slot));
                if(bound == bindings.end())
                {
                    out.hash_entries.push_back(child->hash_entries[slot]);
                    out.display_entries.push_back(child->display_entries[slot]);
                    continue;
                }
                const auto & replacement = *bound->second;
                out.hash_entries.insert(out.hash_entries.end(), replacement.hash_entries.begin(), replacement.hash_entries.end());
                out.display_entries.insert(out.display_entries.end(), replacement.display_entries.begin(), replacement.display_entries.end());
            }
        }
        if(out.hash_entries.empty()) return invalid("no scalar entries");
        return out;
    }

    parse::Result<void> validateConnector(const Connector & connector)
    {
        const auto invalid = [](std::string message) -> parse::Result<void>
        {
            return std::unexpected(parse::ParseError{parse::ParseError::Kind::INVALID_VALUE, std::move(message)});
        };
        if(!pt::isValidSolidityIdentifier(connector.name())) return invalid("Invalid connector name");
        if(connector.name().size() > MAX_U8) return invalid("Connector name is longer than 255 bytes");
        if(connector.dimensions_size() == 0) return invalid("Connector has no dimensions");
        if(static_cast<std::size_t>(connector.dimensions_size()) > MAX_U8) return invalid("Connector has more than 255 dimensions");
        if(!connector.condition_name().empty() && !pt::isValidEntityName(connector.condition_name()))
            return invalid("Invalid condition name");
        if(connector.condition_name().empty() && connector.condition_args_size() != 0)
            return invalid("Condition arguments require a condition");
        if(static_cast<std::size_t>(connector.condition_args_size()) > MAX_U8) return invalid("Condition has more than 255 arguments");
        if(connector.static_ri_size() > static_cast<int>(MAX_U16)) return invalid("Connector has more than 65535 static running instances");
        for(const auto & dimension : connector.dimensions())
        {
            if(!dimension.composite().empty() && !pt::isValidSolidityIdentifier(dimension.composite()))
                return invalid("Invalid composite connector name");
            if(dimension.composite().empty() && !dimension.bindings().empty())
                return invalid("Bindings require a composite dimension");
            if(static_cast<std::size_t>(dimension.transformations_size()) > MAX_U8)
                return invalid("Dimension has more than 255 transformations");
            if(static_cast<std::size_t>(dimension.bindings_size()) > MAX_U8) return invalid("Dimension has more than 255 bindings");
            for(const auto & [slot, name] : dimension.bindings())
            {
                const auto id = parse::parseUint32Decimal(slot);
                if(!id || slot != std::to_string(*id) || *id > MAX_U16) return invalid("Invalid binding slot");
                if(!pt::isValidSolidityIdentifier(name)) return invalid("Invalid binding connector name");
            }
            for(const auto & operation : dimension.transformations())
            {
                if(!pt::isValidEntityName(operation.name())) return invalid("Invalid transformation name");
                if(static_cast<std::size_t>(operation.args_size()) > MAX_U8) return invalid("Transformation has more than 255 arguments");
                if(std::ranges::any_of(operation.args(), [](auto arg) { return arg < 0; }))
                    return invalid("Transformation arguments must be unsigned");
            }
        }
        if(connectorDependencies(connector).size() > MAX_U8) return invalid("Connector has more than 255 dependencies");
        return {};
    }

    parse::Result<pt::ConnectorDefinition> encodeConnectorDefinition(
        const Connector & connector,
        const pt::DependencyAddresses & addresses)
    {
        return encodeDefinition(connector, [&addresses](const pt::DependencyKey & key) -> std::optional<chain::Address>
        {
            const auto found = addresses.find(key);
            if(found == addresses.end()) return std::nullopt;
            return found->second;
        });
    }
}

namespace dcn::parse
{
    namespace
    {
        std::optional<std::int32_t> _parseJsonInt32(const json & json_value)
        {
            if(json_value.is_number_unsigned())
            {
                const auto value = json_value.get<json::number_unsigned_t>();
                if(value > static_cast<json::number_unsigned_t>(std::numeric_limits<std::int32_t>::max()))
                {
                    return std::nullopt;
                }

                return static_cast<std::int32_t>(value);
            }

            if(json_value.is_number_integer())
            {
                const auto value = json_value.get<json::number_integer_t>();
                if(value < static_cast<json::number_integer_t>(std::numeric_limits<std::int32_t>::min()) ||
                   value > static_cast<json::number_integer_t>(std::numeric_limits<std::int32_t>::max()))
                {
                    return std::nullopt;
                }

                return static_cast<std::int32_t>(value);
            }

            return std::nullopt;
        }

        std::optional<ParseError> _validateDimensionSemantics(const Dimension & dimension)
        {
            if(dimension.composite().empty() && dimension.bindings_size() != 0)
            {
                return ParseError{
                    ParseError::Kind::INVALID_VALUE,
                    "bindings are not allowed for scalar dimensions"};
            }

            for(const auto & [slot, _] : dimension.bindings())
            {
                const auto parsed_slot = parseUint32Decimal(slot);
                if(!parsed_slot || slot != std::to_string(*parsed_slot))
                {
                    return ParseError{
                        ParseError::Kind::INVALID_VALUE,
                        std::format("invalid canonical binding slot key `{}`", slot)};
                }
            }

            return std::nullopt;
        }

        std::optional<ParseError> _validateConnectorSemantics(const Connector & connector)
        {
            if(connector.dimensions_size() <= 0)
            {
                return ParseError{
                    ParseError::Kind::INVALID_VALUE,
                    "connector must define at least one dimension"};
            }

            for(const Dimension & dimension : connector.dimensions())
            {
                if(const auto dimension_error = _validateDimensionSemantics(dimension); dimension_error)
                {
                    return *dimension_error;
                }
            }

            return std::nullopt;
        }
    }

    template<>
    Result<json> parseToJson(TransformationDef transform_def, use_json_t)
    {
        json json_obj = json::object();
        json_obj["name"] = transform_def.name();
        json_obj["args"] = transform_def.args();
        return json_obj;
    }

    template<>
    Result<TransformationDef> parseFromJson(json json_obj, use_json_t)
    {
        TransformationDef transform_def;

        if(json_obj.contains("name") == false || !json_obj["name"].is_string())
        {
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "name not found"});
        }
        transform_def.set_name(json_obj["name"].get<std::string>());

        if(json_obj.contains("args"))
        {
            if(!json_obj["args"].is_array())
            {
                return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid args"});
            }
            for(const auto & arg : json_obj["args"])
            {
                const auto parsed_arg = _parseJsonInt32(arg);
                if(!parsed_arg.has_value())
                {
                    return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid args"});
                }

                transform_def.add_args(*parsed_arg);
            }
        }

        return transform_def;
    }

    template<>
    Result<json> parseToJson(Dimension dimension, use_json_t)
    {
        json json_obj = json::object();
        json_obj["composite"] = dimension.composite();
        json_obj["bindings"] = json::object();
        json_obj["transformations"] = json::array();

        for(const auto & [slot, composite] : dimension.bindings())
        {
            json_obj["bindings"][slot] = composite;
        }

        for(const TransformationDef & transform_def : dimension.transformations())
        {
            auto transform_result = parseToJson(transform_def, use_json);
            if(!transform_result)
            {
                return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid transformation"});
            }

            json_obj["transformations"].emplace_back(std::move(*transform_result));
        }

        return json_obj;
    }

    template<>
    Result<Dimension> parseFromJson(json json_obj, use_json_t)
    {
        Dimension dimension;

        if(json_obj.contains("composite"))
        {
            if(!json_obj["composite"].is_string())
            {
                return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid composite"});
            }
            dimension.set_composite(json_obj["composite"].get<std::string>());
        }
        else
        {
            dimension.set_composite("");
        }

        if(json_obj.contains("slot_bindings"))
        {
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "slot_bindings is removed; use bindings"});
        }

        if(json_obj.contains("bindings"))
        {
            if(!json_obj["bindings"].is_object())
            {
                return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid bindings"});
            }

            for(const auto & [slot, binding_json] : json_obj["bindings"].items())
            {
                if(!binding_json.is_string())
                {
                    return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid binding composite"});
                }

                (*dimension.mutable_bindings())[slot] = binding_json.get<std::string>();
            }
        }

        if(json_obj.contains("transformations") == false || !json_obj["transformations"].is_array())
        {
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "transformations not found"});
        }

        for(const auto & transformation_json : json_obj["transformations"])
        {
            auto transformation_def = parseFromJson<TransformationDef>(transformation_json, use_json);
            if(!transformation_def)
            {
                return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid transformation"});
            }

            dimension.add_transformations();
            *dimension.mutable_transformations(dimension.transformations_size() - 1) = *transformation_def;
        }

        if(const auto dimension_error = _validateDimensionSemantics(dimension); dimension_error)
        {
            return std::unexpected(*dimension_error);
        }

        return dimension;
    }

    template<>
    Result<std::string> parseToJson(Dimension dimension, use_protobuf_t)
    {
        google::protobuf::util::JsonPrintOptions options;
        options.add_whitespace = true;
        options.preserve_proto_field_names = true;
        options.always_print_fields_with_no_presence = true;

        std::string json_output;
        auto status = google::protobuf::util::MessageToJsonString(dimension, &json_output, options);

        if(!status.ok())
        {
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid dimension"});
        }

        return json_output;
    }

    template<>
    Result<Dimension> parseFromJson(std::string json_str, use_protobuf_t)
    {
        google::protobuf::util::JsonParseOptions options;

        Dimension dimension;
        auto status = google::protobuf::util::JsonStringToMessage(json_str, &dimension, options);

        if(!status.ok())
        {
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid dimension"});
        }

        if(const auto dimension_error = _validateDimensionSemantics(dimension); dimension_error)
        {
            return std::unexpected(*dimension_error);
        }

        return dimension;
    }

    template<>
    Result<json> parseToJson(Connector connector, use_json_t)
    {
        json json_obj = json::object();
        json_obj["name"] = connector.name();

        json_obj["dimensions"] = json::array();
        for(const Dimension & dimension : connector.dimensions())
        {
            auto dimension_result = parseToJson(dimension, use_json);
            if(!dimension_result)
            {
                return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid dimension"});
            }
            json_obj["dimensions"].emplace_back(std::move(*dimension_result));
        }

        json_obj["condition_name"] = connector.condition_name();
        json_obj["condition_args"] = json::array();
        for(const auto & condition_arg : connector.condition_args())
        {
            json_obj["condition_args"].emplace_back(condition_arg);
        }

        json_obj["static_ri"] = json::object();
        std::vector<std::pair<std::uint32_t, RunningInstance>> sorted_static_ri;
        sorted_static_ri.reserve(static_cast<std::size_t>(connector.static_ri_size()));
        for(const auto & [position, running_instance] : connector.static_ri())
        {
            sorted_static_ri.emplace_back(position, running_instance);
        }
        std::ranges::sort(sorted_static_ri, [](const auto & lhs, const auto & rhs)
        {
            return lhs.first < rhs.first;
        });

        for(const auto & [position, running_instance] : sorted_static_ri)
        {
            auto running_instance_res = parseToJson(running_instance, use_json);
            if(!running_instance_res)
            {
                return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid static_ri value"});
            }

            json_obj["static_ri"][std::to_string(position)] = std::move(*running_instance_res);
        }

        return json_obj;
    }

    template<>
    Result<Connector> parseFromJson(json json_obj, use_json_t)
    {
        Connector connector;

        if(json_obj.contains("name") == false || !json_obj["name"].is_string())
        {
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid name"});
        }
        connector.set_name(json_obj["name"].get<std::string>());

        if(json_obj.contains("feature_name"))
        {
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "feature_name is removed; use dimensions"});
        }

        if(json_obj.contains("dimensions") == false || !json_obj["dimensions"].is_array())
        {
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid dimensions"});
        }
        if(json_obj["dimensions"].empty())
        {
            return std::unexpected(ParseError{
                ParseError::Kind::INVALID_VALUE,
                "connector must define at least one dimension"});
        }

        for(const auto & dimension_json : json_obj["dimensions"])
        {
            auto dimension = parseFromJson<Dimension>(dimension_json, use_json);
            if(!dimension)
            {
                return std::unexpected(dimension.error());
            }

            connector.add_dimensions();
            *connector.mutable_dimensions(connector.dimensions_size() - 1) = *dimension;
        }

        if(json_obj.contains("composite_names"))
        {
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "composite_names is removed; use dimensions[].composite"});
        }

        if(json_obj.contains("composites"))
        {
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "composites is removed; use dimensions[].composite"});
        }

        if(json_obj.contains("condition_name") == false || !json_obj["condition_name"].is_string())
        {
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid condition_name"});
        }
        connector.set_condition_name(json_obj["condition_name"].get<std::string>());

        if(json_obj.contains("condition_args") == false || !json_obj["condition_args"].is_array())
        {
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid condition_args"});
        }
        for(const auto & condition_arg_json : json_obj["condition_args"])
        {
            const auto parsed_arg = _parseJsonInt32(condition_arg_json);
            if(!parsed_arg.has_value())
            {
                return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid condition_args"});
            }

            connector.add_condition_args(*parsed_arg);
        }

        if(json_obj.contains("static_ri"))
        {
            if(!json_obj["static_ri"].is_object())
            {
                return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid static_ri"});
            }

            for(const auto & [position_key, running_instance_json] : json_obj["static_ri"].items())
            {
                const auto position_opt = parse::parseUint32Decimal(position_key);
                if(!position_opt || position_key != std::to_string(*position_opt))
                {
                    return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid static_ri key"});
                }

                auto running_instance_res = parseFromJson<RunningInstance>(running_instance_json, use_json);
                if(!running_instance_res)
                {
                    return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid static_ri value"});
                }

                (*connector.mutable_static_ri())[*position_opt] = *running_instance_res;
            }
        }

        if(const auto connector_error = _validateConnectorSemantics(connector); connector_error)
        {
            return std::unexpected(*connector_error);
        }

        return connector;
    }

    template<>
    Result<std::string> parseToJson(Connector connector, use_protobuf_t)
    {
        google::protobuf::util::JsonPrintOptions options;
        options.add_whitespace = true;
        options.preserve_proto_field_names = true;
        options.always_print_fields_with_no_presence = true;

        std::string json_str;
        auto status = google::protobuf::util::MessageToJsonString(connector, &json_str, options);

        if(!status.ok())
        {
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid connector"});
        }

        return json_str;
    }

    template<>
    Result<Connector> parseFromJson(std::string json_str, use_protobuf_t)
    {
        google::protobuf::util::JsonParseOptions options;

        Connector connector;
        auto status = google::protobuf::util::JsonStringToMessage(json_str, &connector, options);

        if(!status.ok())
        {
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid connector"});
        }

        if(const auto connector_error = _validateConnectorSemantics(connector); connector_error)
        {
            return std::unexpected(*connector_error);
        }

        return connector;
    }

    template<>
    Result<json> parseToJson(ConnectorRecord connector_record, use_json_t)
    {
        json json_obj = json::object();

        auto connector_result = parseToJson(connector_record.connector(), use_json);
        if(!connector_result)
        {
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid connector"});
        }

        json_obj["connector"] = std::move(*connector_result);
        json_obj["author"] = connector_record.author();
        return json_obj;
    }

    template<>
    Result<std::string> parseToJson(ConnectorRecord connector_record, use_protobuf_t)
    {
        google::protobuf::util::JsonPrintOptions options;
        options.add_whitespace = true;
        options.preserve_proto_field_names = true;
        options.always_print_fields_with_no_presence = true;

        std::string json_str;
        auto status = google::protobuf::util::MessageToJsonString(connector_record, &json_str, options);

        if(!status.ok())
        {
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid connector record"});
        }

        return json_str;
    }

    template<>
    Result<ConnectorRecord> parseFromJson(json json_obj, use_json_t)
    {
        ConnectorRecord connector_record;
        if(json_obj.contains("connector") == false)
        {
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid connector"});
        }

        auto connector = parseFromJson<Connector>(json_obj["connector"], use_json);
        if(!connector)
        {
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid connector"});
        }
        *connector_record.mutable_connector() = std::move(*connector);

        if(json_obj.contains("author") == false)
        {
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid author"});
        }
        connector_record.set_author(json_obj["author"].get<std::string>());

        return connector_record;
    }

    template<>
    Result<ConnectorRecord> parseFromJson(std::string json_str, use_protobuf_t)
    {
        google::protobuf::util::JsonParseOptions options;
        options.ignore_unknown_fields = true;

        ConnectorRecord connector_record;
        auto status = google::protobuf::util::JsonStringToMessage(json_str, &connector_record, options);

        if(!status.ok())
        {
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid connector record"});
        }

        return connector_record;
    }
}
