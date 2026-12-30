#pragma once

#include <chrono>
#include <cstdint>
#include <format>
#include <string>
#include <vector>

#include "chain.hpp"
#include "parser.hpp"
#include "crypto.hpp"


namespace dcn::pt
{
    struct PTDeployError 
    {
        enum class Kind : std::uint8_t
        {
            UNKNOWN = 0,
            
            INVALID_INPUT,

            CONNECTOR_ALREADY_REGISTERED,
            CONNECTOR_MISSING,
            CONNECTOR_DIMENSIONS_MISMATCH,

            TRANSFORMATION_ALREADY_REGISTERED,
            TRANSFORMATION_ARGUMENTS_MISMATCH,
            TRANSFORMATION_MISSING,

            CONDITION_ALREADY_REGISTERED,
            CONDITION_ARGUMENTS_MISMATCH,
            CONDITION_MISSING,


            // Local creation refusals; see StorageAdmission.
            STORAGE_BUSY,
            STORAGE_RATE_LIMITED,
            STORAGE_AUTHOR_QUOTA,
            STORAGE_LIMIT,
            DEFINITION_TOO_LARGE,
            DEFINITION_NOT_SAVED,

            // A transformation or condition whose code reaches outside its function body.
            CODE_OUTSIDE_BODY,

        } kind = Kind::UNKNOWN;

        evmc_bytes32 a{};  // first bytes32 (or zero)
        std::chrono::seconds retry_after{};  // for STORAGE_BUSY and STORAGE_RATE_LIMITED
        std::string message{};  // what a client can fix, for INVALID_INPUT and CODE_OUTSIDE_BODY
    };

    struct PTExecuteError
    {
        enum class Kind : std::uint8_t
        {
            UNKNOWN = 0,
            CONDITION_NOT_MET,
            RUNNING_INSTANCE_DUPLICATE,
            RUNNING_INSTANCE_NOT_SORTED,
            RUNNING_INSTANCE_STATIC_OVERRIDE,
            CONNECTOR_MISSING,
            INVALID_INPUT

        } kind = Kind::UNKNOWN;

        evmc_bytes32 a{};  // first bytes32 (or zero)
        std::string message{};
    };

}

namespace dcn::parse
{
    template<>
    Result<pt::PTDeployError> decodeBytes(const std::vector<uint8_t> & bytes);

    template<>
    Result<pt::PTExecuteError> decodeBytes(const std::vector<uint8_t> & bytes);
}

template <>
struct std::formatter<dcn::pt::PTDeployError::Kind> : std::formatter<std::string> {
    auto format(const dcn::pt::PTDeployError::Kind & err, format_context& ctx) const {
        switch(err)
        {
            case dcn::pt::PTDeployError::Kind::INVALID_INPUT : return formatter<string>::format("Invalid input", ctx);

            case dcn::pt::PTDeployError::Kind::CONNECTOR_ALREADY_REGISTERED : return formatter<string>::format("Connector already registered", ctx);
            case dcn::pt::PTDeployError::Kind::CONNECTOR_MISSING : return formatter<string>::format("Connector missing", ctx);
            case dcn::pt::PTDeployError::Kind::CONNECTOR_DIMENSIONS_MISMATCH : return formatter<string>::format("Connector dimensions mismatch", ctx);

            case dcn::pt::PTDeployError::Kind::TRANSFORMATION_ALREADY_REGISTERED : return formatter<string>::format("Transformation already registered", ctx);
            case dcn::pt::PTDeployError::Kind::TRANSFORMATION_ARGUMENTS_MISMATCH : return formatter<string>::format("Transformation arguments mismatch", ctx);
            case dcn::pt::PTDeployError::Kind::TRANSFORMATION_MISSING : return formatter<string>::format("Transformation missing", ctx);
            
            case dcn::pt::PTDeployError::Kind::CONDITION_ALREADY_REGISTERED : return formatter<string>::format("Condition already registered", ctx);
            case dcn::pt::PTDeployError::Kind::CONDITION_ARGUMENTS_MISMATCH : return formatter<string>::format("Condition arguments mismatch", ctx);
            case dcn::pt::PTDeployError::Kind::CONDITION_MISSING : return formatter<string>::format("Condition missing", ctx);

            case dcn::pt::PTDeployError::Kind::UNKNOWN : return formatter<string>::format("Unknown", ctx);
            case dcn::pt::PTDeployError::Kind::STORAGE_BUSY : return formatter<string>::format("Local entity creation is busy; retry later", ctx);
            case dcn::pt::PTDeployError::Kind::STORAGE_RATE_LIMITED : return formatter<string>::format("Local entity creation rate limit reached; retry later", ctx);
            case dcn::pt::PTDeployError::Kind::STORAGE_AUTHOR_QUOTA : return formatter<string>::format("Author local storage quota exhausted", ctx);
            case dcn::pt::PTDeployError::Kind::STORAGE_LIMIT : return formatter<string>::format("Local storage capacity exhausted", ctx);
            case dcn::pt::PTDeployError::Kind::DEFINITION_TOO_LARGE : return formatter<string>::format("Definition exceeds the local size limit", ctx);
            case dcn::pt::PTDeployError::Kind::DEFINITION_NOT_SAVED : return formatter<string>::format("Definition could not be saved", ctx);
            case dcn::pt::PTDeployError::Kind::CODE_OUTSIDE_BODY : return formatter<string>::format("Code outside the function body", ctx);
        }
        return formatter<string>::format("Unknown", ctx);
    }
};

template <>
struct std::formatter<dcn::pt::PTExecuteError::Kind> : std::formatter<std::string> {
    auto format(const dcn::pt::PTExecuteError::Kind & err, format_context& ctx) const {
        switch(err)
        {
            case dcn::pt::PTExecuteError::Kind::CONDITION_NOT_MET : return formatter<string>::format("Condition not met", ctx);
            case dcn::pt::PTExecuteError::Kind::RUNNING_INSTANCE_DUPLICATE : return formatter<string>::format("Running instance duplicate", ctx);
            case dcn::pt::PTExecuteError::Kind::RUNNING_INSTANCE_NOT_SORTED : return formatter<string>::format("Running instance not sorted", ctx);
            case dcn::pt::PTExecuteError::Kind::RUNNING_INSTANCE_STATIC_OVERRIDE : return formatter<string>::format("Running instance static override", ctx);
            case dcn::pt::PTExecuteError::Kind::CONNECTOR_MISSING : return formatter<string>::format("Connector not found", ctx);
            case dcn::pt::PTExecuteError::Kind::INVALID_INPUT : return formatter<string>::format("Invalid input", ctx);

            case dcn::pt::PTExecuteError::Kind::UNKNOWN : return formatter<string>::format("Unknown", ctx);
        }
        return formatter<string>::format("Unknown", ctx);
    }
};
