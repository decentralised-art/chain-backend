#include <algorithm>

#include "error.hpp"

#include <spdlog/spdlog.h>

namespace dcn::parse
{
    template<>
    Result<pt::PTExecuteError> decodeBytes(const std::vector<std::uint8_t> & r)
    {
        if(r.data() == nullptr || r.size() < 4)
        {
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid bytes"});
        }

        std::vector<std::uint8_t> selector;

        selector = chain::constructSelector("ConditionNotMet(bytes32)");
        if (std::equal(selector.begin(), selector.end(), r.data()))
        {
            return pt::PTExecuteError{pt::PTExecuteError::Kind::CONDITION_NOT_MET};
        }

        selector = chain::constructSelector("RunningInstanceDuplicate(uint32)");
        if (std::equal(selector.begin(), selector.end(), r.data()))
        {
            return pt::PTExecuteError{pt::PTExecuteError::Kind::RUNNING_INSTANCE_DUPLICATE};
        }

        selector = chain::constructSelector("RunningInstanceNotSorted(uint32,uint32)");
        if (std::equal(selector.begin(), selector.end(), r.data()))
        {
            return pt::PTExecuteError{pt::PTExecuteError::Kind::RUNNING_INSTANCE_NOT_SORTED};
        }

        selector = chain::constructSelector("RunningInstanceStaticOverride(uint32)");
        if (std::equal(selector.begin(), selector.end(), r.data()))
        {
            return pt::PTExecuteError{pt::PTExecuteError::Kind::RUNNING_INSTANCE_STATIC_OVERRIDE};
        }

        if(r == chain::constructSelector("RunnerConnectorMissing()"))
        {
            return pt::PTExecuteError{.kind = pt::PTExecuteError::Kind::CONNECTOR_MISSING};
        }
        if(const auto error = decodeBytes<pt::PTDeployError>(r); error && !error->message.empty())
        {
            return pt::PTExecuteError{
                .kind = pt::PTExecuteError::Kind::INVALID_INPUT,
                .message = error->message};
        }

        return std::unexpected(ParseError{ParseError::Kind::UNKNOWN, "unknown error"});
    }

    template<>
    Result<pt::PTDeployError> decodeBytes(const std::vector<std::uint8_t> & r)
    {
        if(r.data() == nullptr || r.size() < 4)
        {
            return std::unexpected(ParseError{ParseError::Kind::INVALID_VALUE, "invalid bytes"});
        }

        std::vector<std::uint8_t> selector;

        if(r.size() == 4)
        {
            static constexpr const char * errors[][2] = {
                {"EmptyEntityName()", "name is empty"},
                {"ZeroContentHash()", "content hash is zero"},
                {"EmptyCreationCode()", "creation code is empty"},
                {"EntityDeploymentFailed()", "entity deployment failed"},
                {"EmptyRuntimeCode()", "entity has no runtime code"},
                {"EntityKindMismatch()", "entity kind mismatch"},
                {"EntityProtocolVersionMismatch()", "entity protocol version mismatch"},
                {"EntityNameMismatch()", "entity name mismatch"},
                {"EntityContentHashMismatch()", "entity content hash mismatch"},
                {"ZeroOwner()", "owner is zero"},
                {"NotOwner()", "Caller is not owner"},
                {"ZeroDimensions()", "dimensions is zero"},
                {"ConnectorDependencyMismatch()", "connector dependency is not the entity registered under its name"},
                {"ConnectorDefinitionMalformed()", "connector definition is malformed"},
                {"ConnectorTooLarge()", "connector definition exceeds the clone code size limit"},
                {"ConnectorTooDeep()", "connectors nest at most 256 levels"},
                {"InvalidScalarHashes()", "invalid scalar hashes"},
                {"ScalarIdOutOfRange()", "scalar id out of range"},
                {"ArgumentCountMismatch()", "wrong number of arguments"},
                {"InvalidParticlesCount()", "number of particles must be greater than 0"},
                {"ParticleIndexOutOfRange()", "a particle index runs past the uint32 range"},
                {"TransformationOutputMismatch()", "a transformation returned a different number of values than it was asked for"},
                {"RunnerConnectorMissing()", "cannot find connector"},
            };
            for(const auto & error : errors)
            {
                if(chain::constructSelector(error[0]) == r)
                {
                    return pt::PTDeployError{
                        .kind = pt::PTDeployError::Kind::INVALID_INPUT,
                        .message = error[1]};
                }
            }
        }

        selector = chain::constructSelector("ConnectorAlreadyRegistered(bytes32)");
        if (std::equal(selector.begin(), selector.end(), r.data()))
        {
            return pt::PTDeployError{pt::PTDeployError::Kind::CONNECTOR_ALREADY_REGISTERED};
        }

        selector = chain::constructSelector("ConnectorMissing(bytes32)");
        if (std::equal(selector.begin(), selector.end(), r.data()))
        {
            return pt::PTDeployError{pt::PTDeployError::Kind::CONNECTOR_MISSING};
        }

        selector = chain::constructSelector("ConnectorDimensionsMismatch(bytes32)");
        if (std::equal(selector.begin(), selector.end(), r.data()))
        {
            return pt::PTDeployError{pt::PTDeployError::Kind::CONNECTOR_DIMENSIONS_MISMATCH};
        }

        selector = chain::constructSelector("TransformationAlreadyRegistered(bytes32)");
        if (std::equal(selector.begin(), selector.end(), r.data()))
        {
            return pt::PTDeployError{pt::PTDeployError::Kind::TRANSFORMATION_ALREADY_REGISTERED};
        }

        selector = chain::constructSelector("TransformationArgumentsMismatch(bytes32)");
        if (std::equal(selector.begin(), selector.end(), r.data()))
        {
            return pt::PTDeployError{pt::PTDeployError::Kind::TRANSFORMATION_ARGUMENTS_MISMATCH};
        }

        selector = chain::constructSelector("TransformationMissing(bytes32)");
        if (std::equal(selector.begin(), selector.end(), r.data()))
        {
            return pt::PTDeployError{pt::PTDeployError::Kind::TRANSFORMATION_MISSING};
        }

        selector = chain::constructSelector("ConditionAlreadyRegistered(bytes32)");
        if (std::equal(selector.begin(), selector.end(), r.data()))
        {
            return pt::PTDeployError{pt::PTDeployError::Kind::CONDITION_ALREADY_REGISTERED};
        }

        selector = chain::constructSelector("ConditionArgumentsMismatch(bytes32)");
        if (std::equal(selector.begin(), selector.end(), r.data()))
        {
            return pt::PTDeployError{pt::PTDeployError::Kind::CONDITION_ARGUMENTS_MISMATCH};
        }

        selector = chain::constructSelector("ConditionMissing(bytes32)");
        if (std::equal(selector.begin(), selector.end(), r.data()))
        {
            return pt::PTDeployError{pt::PTDeployError::Kind::CONDITION_MISSING};
        }

        return std::unexpected{ParseError{ParseError::Kind::UNKNOWN, "unknown error"}};
    }

}
