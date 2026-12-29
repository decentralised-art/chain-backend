#include "api.hpp"

#include <algorithm>

namespace dcn
{
    namespace
    {
        // The runner allocates particles_count words per scalar, so both bounds cap the
        // work a request can ask for before any EVM runs.
        constexpr std::uint32_t MAX_PARTICLES_COUNT = 65536;
        constexpr int MAX_DYNAMIC_RUNNING_INSTANCES = 4096;

        http::Response makeResponse()
        {
            http::Response response;
            response.setCode(http::Code::Unknown)
                    .setVersion("HTTP/1.1")
                    .setHeader(http::Header::AccessControlAllowOrigin, "*")
                    .setHeader(http::Header::ContentType, "application/json")
                    .setHeader(http::Header::CacheControl, "no-store")
                    .setHeader(http::Header::Connection, "close");
            return response;
        }

        http::Response failure(const http::Code code, const std::string & message)
        {
            http::Response response = makeResponse();
            response.setCode(code).setBodyWithContentLength(json{{"message", message}}.dump());
            return response;
        }

        // Calldata for Runner.genWithPaths(address,string,uint32,(uint32,uint32,uint32)[]), which
        // looks the connector up in `registry`, with the dynamic running instances sorted by
        // position as the runner requires. It returns the particles and the path of each scalar
        // from one walk, so both describe the same connector.
        std::vector<std::uint8_t> encodeGenCall(const chain::Address & registry, const ExecuteRequest & request)
        {
            std::vector<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>> dynamic_ri;
            dynamic_ri.reserve(static_cast<std::size_t>(request.dynamic_ri_size()));
            for(const auto & [position, running_instance] : request.dynamic_ri())
            {
                dynamic_ri.emplace_back(position, running_instance.start_point(), running_instance.transformation_shift());
            }
            std::ranges::sort(dynamic_ri, {}, [](const auto & entry) { return std::get<0>(entry); });

            std::vector<std::uint8_t> calldata = chain::constructSelector("genWithPaths(address,string,uint32,(uint32,uint32,uint32)[])");
            const std::vector<std::uint8_t> arguments = pt::abi::encodeTuple({
                pt::abi::addressComponent(registry),
                pt::abi::stringComponent(request.connector_name()),
                pt::abi::uintComponent(request.particles_count()),
                pt::abi::Component{.dynamic = true, .data = evm::encodeAsArg(dynamic_ri)}});
            calldata.insert(calldata.end(), arguments.begin(), arguments.end());
            return calldata;
        }

        // A revert is the runner refusing this request, not a server fault.
        http::Response rejected(const std::vector<std::uint8_t> & revert_data)
        {
            if(const auto pt_error = parse::decodeBytes<pt::PTExecuteError>(revert_data))
            {
                if(pt_error->kind == pt::PTExecuteError::Kind::CONNECTOR_MISSING)
                {
                    return failure(http::Code::NotFound, "Connector not found");
                }
                return failure(http::Code::BadRequest, std::format("Execution rejected: {}",
                    pt_error->message.empty() ? std::format("{}", pt_error->kind) : pt_error->message));
            }

            const auto reason = chain::decodeRevertReason(revert_data);
            return failure(http::Code::BadRequest, std::format(
                "Execution rejected: {}", reason.value_or(chain::bytesToHex(revert_data))));
        }

        std::expected<json, http::Response> decodeParticles(const std::vector<std::uint8_t> & output)
        {
            const auto particles = pt::decodeParticles(output);
            if(!particles)
            {
                return std::unexpected(failure(http::Code::InternalServerError, "Failed to decode particles"));
            }
            auto body = parse::parseToJson(*particles, parse::use_json);
            if(!body)
            {
                return std::unexpected(failure(http::Code::InternalServerError, "Failed to parse json output"));
            }
            return std::move(*body);
        }

        http::Response ok(const json & body)
        {
            http::Response response = makeResponse();
            response.setCode(http::Code::OK).setBodyWithContentLength(body.dump());
            return response;
        }

        /// Request validation shared by /execute and /simulate. Both only read state through
        /// the view Runner.genWithPaths, so neither asks for a login.
        std::expected<ExecuteRequest, http::Response> beginExecution(
            const http::Request & request,
            const std::vector<server::RouteArg> & args)
        {
            if(!args.empty())
            {
                return std::unexpected(failure(http::Code::BadRequest, "Unexpected arguments"));
            }

            auto execute_request = parse::parseFromJson<ExecuteRequest>(request.getBody(), parse::use_protobuf);
            if(!execute_request)
            {
                return std::unexpected(failure(http::Code::BadRequest, "Failed to parse execute request"));
            }
            if(execute_request->particles_count() == 0 || execute_request->particles_count() > MAX_PARTICLES_COUNT)
            {
                return std::unexpected(failure(http::Code::BadRequest, std::format(
                    "particles_count must be between 1 and {}", MAX_PARTICLES_COUNT)));
            }
            if(execute_request->dynamic_ri_size() > MAX_DYNAMIC_RUNNING_INSTANCES)
            {
                return std::unexpected(failure(http::Code::BadRequest, std::format(
                    "at most {} dynamic running instances are accepted", MAX_DYNAMIC_RUNNING_INSTANCES)));
            }

            return std::move(*execute_request);
        }
    }

    asio::awaitable<http::Response> OPTIONS_execute(const http::Request &, std::vector<server::RouteArg>, server::QueryArgsList)
    {
        http::Response response;
        response.setCode(http::Code::NoContent)
                .setVersion("HTTP/1.1")
                .setHeader(http::Header::AccessControlAllowOrigin, "*")
                .setHeader(http::Header::AccessControlAllowMethods, "POST, OPTIONS")
                .setHeader(http::Header::AccessControlAllowHeaders, "Content-Type")
                .setHeader(http::Header::AccessControlMaxAge, "600")
                .setHeader(http::Header::Connection, "close");

        co_return response;
    }

    asio::awaitable<http::Response> POST_execute(
        const http::Request & request,
        std::vector<server::RouteArg> args,
        server::QueryArgsList,
        const ChainAccess * chain)
    {
        auto begun = beginExecution(request, args);
        if(!begun) co_return std::move(begun.error());

        if(chain == nullptr)
        {
            co_return failure(http::Code::ServiceUnavailable, "On-chain execution is not configured on this server");
        }
        if(chain->runner.empty())
        {
            co_return failure(http::Code::ServiceUnavailable, "No runner is configured for on-chain execution");
        }

        // The tag is resolved to one block first and the call is pinned to that block's
        // hash, so the answer names exactly the chain state it came from.
        const auto block = co_await chain->client->blockByTag(chain->execute_block_tag);
        if(!block || !*block)
        {
            co_return failure(http::Code::ServiceUnavailable, std::format(
                "Cannot read the '{}' block: {}",
                chain->execute_block_tag,
                block ? std::string("the endpoint does not serve it") : block.error().message));
        }
        const rpc::BlockHeader & header = **block;

        // The chain answers: nothing here consults the server's own view of the registry,
        // so a connector counts as soon as it is registered at that block.
        const auto output = co_await chain->client->callAtBlock(
            chain->runner,
            chain::bytesToHex(encodeGenCall(chain->registry, *begun)),
            header.hash,
            chain->execute_max_gas);
        if(!output)
        {
            if(output.error().kind != rpc::RpcError::Kind::EXECUTION)
            {
                co_return failure(http::Code::ServiceUnavailable, std::format(
                    "On-chain execution is unavailable: {}", output.error().message));
            }
            const auto revert_data = evmc::from_hex(output.error().data);
            if(revert_data && !revert_data->empty())
            {
                co_return rejected(std::vector<std::uint8_t>(revert_data->begin(), revert_data->end()));
            }
            // Out of gas under the cap, or a provider-side execution limit.
            co_return failure(http::Code::BadRequest, std::format(
                "Execution rejected: {}", output.error().message));
        }

        const auto bytes = evmc::from_hex(*output);
        if(!bytes)
        {
            co_return failure(http::Code::BadGateway, "Chain returned a malformed result");
        }
        auto particles = decodeParticles(std::vector<std::uint8_t>(bytes->begin(), bytes->end()));
        if(!particles) co_return std::move(particles.error());

        // Anyone can check the result by calling the runner at the same block.
        co_return ok(json{
            {"block_number", header.number},
            {"block_hash", header.hash},
            {"runner", chain->runner},
            {"registry", chain::addressToHex(chain->registry)},
            {"particles", std::move(*particles)}});
    }

    asio::awaitable<http::Response> POST_simulate(
        const http::Request & request,
        std::vector<server::RouteArg> args,
        server::QueryArgsList,
        registry::Registry & registry,
        evm::EVM & evm,
        const config::Config & config)
    {
        // Entities created here reach the registry only through the in-process EVM's event
        // source, so without it a simulation would run against a registry missing them.
        if(!config.chain_ingestion.use_local_evm_source)
        {
            co_return failure(http::Code::Forbidden, "Simulation is disabled on this server");
        }

        auto begun = beginExecution(request, args);
        if(!begun) co_return std::move(begun.error());
        const ExecuteRequest & execute_request = *begun;

        const std::string & connector_name = execute_request.connector_name();
        if(!co_await registry.hasConnector(connector_name))
        {
            co_return failure(http::Code::NotFound, "Connector not found");
        }

        // A connector known only from a chain is materialized in the local EVM, together
        // with its dependencies, from its projected registry state. Another request can select
        // the other registration of the name (local or chain) in between, so the runner only
        // runs when, in the same EVM step, the name still resolves to what was deployed here.
        const bool chain_only = !co_await registry.hasLocalEntity(pt::EntityKind::CONNECTOR, connector_name);
        std::vector<std::uint8_t> resolve_call = chain::constructSelector("resolve(uint8,string)");
        const auto resolve_args = pt::abi::encodeTuple({
            pt::abi::uintComponent(static_cast<unsigned>(pt::EntityKind::CONNECTOR)),
            pt::abi::stringComponent(connector_name)});
        resolve_call.insert(resolve_call.end(), resolve_args.begin(), resolve_args.end());

        // Runner.genWithPaths is a view that never reads msg.sender, so the runner calls itself.
        // It runs under the gas cap of POST /execute.
        const std::uint64_t max_gas = config.execute.max_gas;
        co_await evm.setGas(evm.getRunnerAddress(), max_gas);

        constexpr int MAX_ATTEMPTS = 3;
        std::expected<std::vector<std::uint8_t>, chain::ExecuteError> exec_result;
        for(int attempt = 1; ; ++attempt)
        {
            std::string reason;
            const auto deployed = co_await loader::ensureConnectorDeployed(evm, registry, connector_name, config.storage_path, &reason);
            if(!deployed)
            {
                if(chain_only)
                {
                    co_return failure(http::Code::ServiceUnavailable, reason.empty()
                        ? std::string("Chain connector cannot be simulated: it or a dependency could not be deployed on the local EVM")
                        : std::format("Chain connector cannot be simulated: {}", reason));
                }
                co_return failure(http::Code::InternalServerError, "Connector deployment invariant failed");
            }

            auto results = co_await evm.executeAll({
                {.sender = evm.getRunnerAddress(), .recipient = evm.getRegistryAddress(),
                    .input = resolve_call, .gas_limit = evm::DEFAULT_GAS_LIMIT},
                {.sender = evm.getRunnerAddress(), .recipient = evm.getRunnerAddress(),
                    .input = encodeGenCall(evm.getRegistryAddress(), execute_request), .gas_limit = max_gas}});
            const auto resolved = results[0] ? chain::readAddressWord(*results[0]) : std::nullopt;
            if(!resolved)
            {
                co_return failure(http::Code::InternalServerError, "Failed to resolve the connector in the local registry");
            }
            if(*resolved == *deployed)
            {
                exec_result = std::move(results[1]);
                break;
            }
            if(attempt == MAX_ATTEMPTS)
            {
                co_return failure(http::Code::ServiceUnavailable,
                    "Connector registration changed during the simulation; retry");
            }
        }
        if(!exec_result)
        {
            if(exec_result.error().kind == chain::ExecuteError::Kind::TRANSACTION_REVERTED)
            {
                if(exec_result.error().result_bytes.empty())
                {
                    // Out of gas under the cap, or another failure without revert data.
                    co_return failure(http::Code::BadRequest, std::format(
                        "Execution rejected: {} within the gas cap of {}", exec_result.error().message, max_gas));
                }
                co_return rejected(exec_result.error().result_bytes);
            }
            co_return failure(http::Code::InternalServerError, std::format(
                "Failed to execute code : {}", exec_result.error().kind));
        }

        auto particles = decodeParticles(exec_result.value());
        if(!particles) co_return std::move(particles.error());
        co_return ok(*particles);
    }
}
