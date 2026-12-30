#include "api.hpp"

#include "pt_reads.hpp"

namespace dcn
{
    asio::awaitable<std::optional<http::Response>> admitLocalEntityName(
        registry::Registry & registry,
        const ChainAccess * chain,
        const pt::EntityKind kind,
        const std::string & name)
    {
        http::Response response;
        response.setCode(http::Code::Unknown)
                .setVersion("HTTP/1.1")
                .setHeader(http::Header::AccessControlAllowOrigin, "*")
                .setHeader(http::Header::ContentType, "application/json")
                .setHeader(http::Header::Connection, "close");
        const auto refuse = [&](const http::Code code, const std::string & message)
        {
            response.setCode(code).setBodyWithContentLength(json{{"message", message}}.dump());
            return std::optional<http::Response>(std::move(response));
        };

        if(!pt::isValidEntityName(name))
        {
            co_return refuse(http::Code::BadRequest, std::format(
                "Name must start with a letter or '_', contain only letters, digits and '_', "
                "and be at most {} characters", pt::MAX_ENTITY_NAME_LENGTH));
        }

        const std::string reserved = std::format("{} name is reserved on chain", pt::entityKindName(kind));
        if(co_await registry.hasRemoteEntity(kind, name))
        {
            co_return refuse(http::Code::Conflict, reserved);
        }
        if(chain == nullptr)
        {
            co_return std::nullopt;
        }

        const auto contains = co_await rpc::registryContainsEntity(*chain->client, chain::addressToHex(chain->registry), kind, name);
        if(!contains)
        {
            spdlog::warn("Live on-chain name check for '{}' failed: {}", name, contains.error().message);
            co_return refuse(http::Code::ServiceUnavailable, "Live on-chain name check is unavailable");
        }
        if(*contains)
        {
            co_return refuse(http::Code::Conflict, reserved);
        }
        co_return std::nullopt;
    }

    http::Code deployFailureCode(const pt::PTDeployError & error)
    {
        using Kind = pt::PTDeployError::Kind;
        switch(error.kind)
        {
            case Kind::STORAGE_BUSY:            return http::Code::ServiceUnavailable;
            case Kind::STORAGE_RATE_LIMITED:    return http::Code::TooManyRequests;
            case Kind::STORAGE_AUTHOR_QUOTA:     return http::Code::Forbidden;
            case Kind::DEFINITION_TOO_LARGE:    return http::Code::PayloadTooLarge;
            case Kind::STORAGE_LIMIT:           return http::Code::InsufficientStorage;
            // UNKNOWN is what the server could not do itself: run the compiler, store code.
            case Kind::DEFINITION_NOT_SAVED:
            case Kind::UNKNOWN:                 return http::Code::InternalServerError;
            default:                            return http::Code::BadRequest;
        }
    }

    std::string deployFailureMessage(const std::string_view failed, const pt::PTDeployError & error)
    {
        return error.message.empty()
            ? std::format("{}. Error: {}", failed, error.kind)
            : std::format("{}. Error: {}: {}", failed, error.kind, error.message);
    }

    void setDeployFailure(http::Response & response, const std::string_view entity, const pt::PTDeployError & error)
    {
        if(error.retry_after > std::chrono::seconds::zero())
        {
            response.setHeader(http::Header::RetryAfter, std::to_string(error.retry_after.count()));
        }
        response.setCode(deployFailureCode(error))
            .setBodyWithContentLength(json {
                {"message", deployFailureMessage(std::format("Failed to deploy {}", entity), error)}
            }.dump());
    }

    std::optional<std::string> entityCodeRefusal(
        const std::string & request_body, const std::uint32_t args_count, const std::string_view sol_src)
    {
        // The parsed request reads an omitted args_count as 0, so its presence is checked on
        // the JSON itself; its type was checked when the request was parsed.
        const json body = json::parse(request_body, nullptr, false);
        const auto stated = body.is_object() ? body.find("args_count") : body.end();
        if(stated == body.end() || stated->is_null())
        {
            return std::format(
                "args_count is required: the number of arguments the function body reads, from 0 to {}",
                pt::MAX_ENTITY_ARGS_COUNT);
        }
        return pt::checkEntityInput(args_count, sol_src);
    }

    asio::awaitable<http::Response> GET_version(const http::Request & request, std::vector<server::RouteArg>, server::QueryArgsList, const std::string & build_timestamp)
    {
        http::Response response;
        response.setCode(http::Code::OK)
                .setVersion("HTTP/1.1")
                .setHeader(http::Header::AccessControlAllowOrigin, "*")
                .setHeader(http::Header::CacheControl, "public, max-age=60")
                .setHeader(http::Header::ContentType, "application/json")
                .setHeader(http::Header::Connection, "close")
                .setBodyWithContentLength(json {
                    {"version", std::format("{}.{}.{}", dcn::MAJOR_VERSION, dcn::MINOR_VERSION, dcn::PATCH_VERSION)}, 
                    {"build_timestamp", build_timestamp}
                }.dump());

        co_return response;
    }
}