#include <cstring>
#include <format>

#include "crypto.hpp"

#include "condition.hpp"
#include "entity_source.hpp"
#include "solidity_identifier.hpp"

namespace dcn
{
    parse::Result<pt::EntitySolidity> constructConditionSolidityCode(const Condition & condition)
    {
        /* ------------- EXAMPLE -------------
        //SPDX-License-Identifier: MIT
        pragma solidity >=0.8.2 <0.9.0;
        import "condition/ConditionBase.sol";
        contract ConditionA is ConditionBase{
        constructor(bytes32 contentHash_) ConditionBase(contentHash_){}
        function identity() external view returns (uint8, uint64, string memory, bytes32){bytes32 h = _contentHash; assembly ("memory-safe"){let p := mload(0x40) mstore(p, 2) mstore(add(p, 0x20), PT_ENTITY_VERSION) mstore(add(p, 0x40), 0x80) mstore(add(p, 0x60), h) mstore(add(p, 0x80), 10) mstore(add(p, 0xa0), 0x436f6e646974696f6e4100000000000000000000000000000000000000000000) return(p, 0xc0)}}
        function getArgsCount() public pure override returns (uint32){return 1;}
        function check(int32 [] calldata args) view external returns (bool){
        if(args.length != getArgsCount()) revert ArgumentCountMismatch();
        return args[0] > 0;
        }
        }
        */

        if(!pt::isValidSolidityIdentifier(condition.name()))
        {
            spdlog::error("Condition `{}` has invalid Solidity identifier name", condition.name());
            return std::unexpected(parse::ParseError{
                parse::ParseError::Kind::INVALID_VALUE,
                std::format("Condition `{}` has invalid Solidity identifier name", condition.name())});
        }
        if(const auto refused = pt::checkEntityInput(condition.args_count(), condition.sol_src()))
        {
            return std::unexpected(parse::ParseError{parse::ParseError::Kind::INVALID_VALUE, *refused});
        }

        // The user-written body is the only text not written here; checkEntityContract later
        // proves on the compiled syntax tree that it stayed inside the function body.
        pt::EntitySolidity generated;
        generated.args_count = condition.args_count();
        generated.code = "//SPDX-License-Identifier: MIT\n"
                "pragma solidity >=0.8.2 <0.9.0;\n"
                "import \"condition/ConditionBase.sol\";\n"
                "contract " + condition.name() + " is ConditionBase{\n"
                "constructor(bytes32 contentHash_) ConditionBase(contentHash_){}\n"
                + pt::entityIdentityFunction(pt::EntityKind::CONDITION, condition.name()) +
                "function getArgsCount() public pure override returns (uint32){return "
                + std::to_string(condition.args_count()) + ";}\n"
                "function check(int32 [] calldata args) view external returns (bool){\n";
        generated.block_begin = generated.code.size() - 2;
        generated.code += "if(args.length != getArgsCount()) revert ArgumentCountMismatch();\n";
        generated.body_begin = generated.code.size();
        generated.code += condition.sol_src() + "\n}";
        generated.block_end = generated.code.size();
        generated.code += "\n}";
        return generated;
    }
}

namespace dcn::parse
{
    template<>
    Result<json> parseToJson(Condition condition, use_json_t)
    {
        json json_obj;

        json_obj["name"] = condition.name();
        json_obj["args_count"] = condition.args_count();
        // Always present; null while the deployed runtime code is unknown.
        json_obj["runtime_code"] = condition.has_runtime_code() ? json(condition.runtime_code()) : json(nullptr);

        return json_obj;
    }

    template<>
    Result<Condition> parseFromJson(json json_obj, use_json_t)
    {
        Condition condition;

        if (json_obj.contains("name")) {
            condition.set_name(json_obj["name"].get<std::string>());
        }
        else return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid name"});
        

        // sol_src is an execution input, kept in the local definition of an entity created here.
        if (json_obj.contains("sol_src")) {
            condition.set_sol_src(json_obj["sol_src"].get<std::string>());
        }

        if (json_obj.contains("args_count")) {
            condition.set_args_count(json_obj["args_count"].get<std::uint32_t>());
        }

        return condition;
    }

    template<>
    Result<std::string> parseToJson(Condition condition, use_protobuf_t)
    {
        google::protobuf::util::JsonPrintOptions options;
        options.add_whitespace = true;
        options.preserve_proto_field_names = true; // Use snake_case from proto
        options.always_print_fields_with_no_presence = true;

        std::string json_str;
        auto status = google::protobuf::util::MessageToJsonString(condition, &json_str, options);

        if (!status.ok()) return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid condition"});

        return json_str;
    }

    template<>
    Result<Condition> parseFromJson(std::string json_str, use_protobuf_t)
    {
        google::protobuf::util::JsonParseOptions options;

        Condition condition;

        auto status = google::protobuf::util::JsonStringToMessage(json_str, &condition, options);

        if(!status.ok()) return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid condition"});

        return condition;
    }

    template<>
    Result<json> parseToJson(ConditionRecord condition_record, use_json_t)
    {
        json json_obj = json::object();

        auto condition_result = parseToJson(condition_record.condition(), use_json);
        if(!condition_result) return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid condition"});

        json_obj["condition"] = std::move(*condition_result);
        json_obj["author"] = condition_record.author();
        return json_obj;
    }

    template<>
    Result<std::string> parseToJson(ConditionRecord condition_record, use_protobuf_t)
    {
        google::protobuf::util::JsonPrintOptions options;
        options.add_whitespace = true;
        options.preserve_proto_field_names = true; // Use snake_case from proto
        options.always_print_fields_with_no_presence = true;

        std::string json_str;
        auto status = google::protobuf::util::MessageToJsonString(condition_record, &json_str, options);

        if (!status.ok()) return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid condition record"});

        return json_str;
    }

    template<>
    Result<ConditionRecord> parseFromJson(json json_obj, use_json_t)
    {
        ConditionRecord condition_record;
        if (json_obj.contains("condition") == false)
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid condition"});

        auto condition = parseFromJson<Condition>(json_obj["condition"], use_json);

        if(!condition)
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid condition"});

        *condition_record.mutable_condition() = std::move(*condition);

        if (json_obj.contains("author") == false)
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid author"});
        
        condition_record.set_author(json_obj["author"].get<std::string>());

        return condition_record;
    }

    template<>
    Result<ConditionRecord> parseFromJson(std::string json_str, use_protobuf_t)
    {
        google::protobuf::util::JsonParseOptions options;
        options.ignore_unknown_fields = true;

        ConditionRecord condition_record;

        auto status = google::protobuf::util::JsonStringToMessage(json_str, &condition_record, options);

        if(!status.ok()) return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid condition record"});

        return condition_record;
    }

}
