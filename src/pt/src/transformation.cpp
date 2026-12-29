#include <cstring>
#include <format>

#include "crypto.hpp"

#include "transformation.hpp"
#include "entity_source.hpp"
#include "solidity_identifier.hpp"

namespace dcn
{
    parse::Result<pt::EntitySolidity> constructTransformationSolidityCode(const Transformation & transformation)
    {
        /* ------------- EXAMPLE -------------
        //SPDX-License-Identifier: MIT
        pragma solidity ^0.8.0;
        import "transformation/TransformationBase.sol";
        contract Add is TransformationBase{
        constructor(bytes32 contentHash_) TransformationBase(contentHash_){}
        function identity() external view returns (uint8, uint64, string memory, bytes32){bytes32 h = _contentHash; assembly ("memory-safe"){let p := mload(0x40) mstore(p, 1) mstore(add(p, 0x20), PT_ENTITY_VERSION) mstore(add(p, 0x40), 0x80) mstore(add(p, 0x60), h) mstore(add(p, 0x80), 3) mstore(add(p, 0xa0), 0x4164640000000000000000000000000000000000000000000000000000000000) return(p, 0xc0)}}
        function getArgsCount() public pure override returns (uint32){return 1;}
        function _runImpl(uint32 x, uint32 [] memory args) internal view virtual override returns (uint32){
        return x + args[0];
        }
        }
        */

        if(!pt::isValidSolidityIdentifier(transformation.name()))
        {
            spdlog::error("Transformation `{}` has invalid Solidity identifier name", transformation.name());
            return std::unexpected(parse::ParseError{
                parse::ParseError::Kind::INVALID_VALUE,
                std::format("Transformation `{}` has invalid Solidity identifier name", transformation.name())});
        }
        if(const auto refused = pt::checkEntityInput(transformation.args_count(), transformation.sol_src()))
        {
            return std::unexpected(parse::ParseError{parse::ParseError::Kind::INVALID_VALUE, *refused});
        }

        // The user-written body is the only text not written here; checkEntityContract later
        // proves on the compiled syntax tree that it stayed inside the function body.
        pt::EntitySolidity generated;
        generated.args_count = transformation.args_count();
        generated.code = "//SPDX-License-Identifier: MIT\n"
                "pragma solidity ^0.8.0;\n"
                "import \"transformation/TransformationBase.sol\";\n"
                "contract " + transformation.name() + " is TransformationBase{\n"
                "constructor(bytes32 contentHash_) TransformationBase(contentHash_){}\n"
                + pt::entityIdentityFunction(pt::EntityKind::TRANSFORMATION, transformation.name()) +
                "function getArgsCount() public pure override returns (uint32){return "
                + std::to_string(transformation.args_count()) + ";}\n"
                "function _runImpl(uint32 x, uint32 [] memory args) internal view virtual override returns (uint32){\n";
        generated.block_begin = generated.code.size() - 2;
        generated.body_begin = generated.code.size();
        generated.code += transformation.sol_src() + "\n}";
        generated.block_end = generated.code.size();
        generated.code += "\n}";
        return generated;
    }
}

namespace dcn::parse
{
    template<>
    Result<json> parseToJson(Transformation transformation, use_json_t)
    {
        json json_obj;

        json_obj["name"] = transformation.name();
        json_obj["args_count"] = transformation.args_count();
        // Always present; null while the deployed runtime code is unknown.
        json_obj["runtime_code"] = transformation.has_runtime_code() ? json(transformation.runtime_code()) : json(nullptr);

        return json_obj;
    }

    template<>
    Result<Transformation> parseFromJson(json json_obj, use_json_t)
    {
        Transformation transformation;

        if (json_obj.contains("name")) {
            transformation.set_name(json_obj["name"].get<std::string>());
        }
        else return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid name"});
        

        // sol_src is an execution input, kept in the local definition of an entity created here.
        if (json_obj.contains("sol_src")) {
            transformation.set_sol_src(json_obj["sol_src"].get<std::string>());
        }

        if (json_obj.contains("args_count")) {
            transformation.set_args_count(json_obj["args_count"].get<std::uint32_t>());
        }

        return transformation;
    }

    template<>
    Result<std::string> parseToJson(Transformation transformation, use_protobuf_t)
    {
        google::protobuf::util::JsonPrintOptions options;
        options.add_whitespace = true;
        options.preserve_proto_field_names = true; // Use snake_case from proto
        options.always_print_fields_with_no_presence = true;

        std::string json_str;
        auto status = google::protobuf::util::MessageToJsonString(transformation, &json_str, options);

        if (!status.ok()) return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid transformation"});

        return json_str;
    }

    template<>
    Result<Transformation> parseFromJson(std::string json_str, use_protobuf_t)
    {
        google::protobuf::util::JsonParseOptions options;

        Transformation transformation;

        auto status = google::protobuf::util::JsonStringToMessage(json_str, &transformation, options);

        if(!status.ok()) return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid transformation"});

        return transformation;
    }

    template<>
    Result<json> parseToJson(TransformationRecord transformation_record, use_json_t)
    {
        json json_obj = json::object();

        auto transformation_result = parseToJson(transformation_record.transformation(), use_json);
        if(!transformation_result) return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid transformation"});

        json_obj["transformation"] = std::move(*transformation_result);
        json_obj["author"] = transformation_record.author();
        return json_obj;
    }

    template<>
    Result<std::string> parseToJson(TransformationRecord transformation_record, use_protobuf_t)
    {
        google::protobuf::util::JsonPrintOptions options;
        options.add_whitespace = true;
        options.preserve_proto_field_names = true; // Use snake_case from proto
        options.always_print_fields_with_no_presence = true;

        std::string json_str;
        auto status = google::protobuf::util::MessageToJsonString(transformation_record, &json_str, options);

        if (!status.ok()) return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid transformation record"});

        return json_str;
    }

    template<>
    Result<TransformationRecord> parseFromJson(json json_obj, use_json_t)
    {
        TransformationRecord transformation_record;
        if (json_obj.contains("transformation") == false)
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid transformation"});

        auto transformation = parseFromJson<Transformation>(json_obj["transformation"], use_json);

        if(!transformation)
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid transformation"});

        *transformation_record.mutable_transformation() = std::move(*transformation);

        if (json_obj.contains("author") == false)
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid author"});
        
        transformation_record.set_author(json_obj["author"].get<std::string>());

        return transformation_record;
    }

    template<>
    Result<TransformationRecord> parseFromJson(std::string json_str, use_protobuf_t)
    {
        google::protobuf::util::JsonParseOptions options;
        options.ignore_unknown_fields = true;

        TransformationRecord transformation_record;

        auto status = google::protobuf::util::JsonStringToMessage(json_str, &transformation_record, options);

        if(!status.ok()) return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid transformation record"});

        return transformation_record;
    }

}
