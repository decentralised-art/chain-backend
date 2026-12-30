#pragma once

#include <cstdint>
#include <expected>
#include <format>
#include <string>
#include <tuple>
#include <vector>

#include "decentralised_art.hpp"

namespace dcn::tests
{
    // Calldata of Runner.gen(registry, name, particlesCount, dynamicRi), or of genWithPaths with
    // the same arguments.
    inline std::vector<std::uint8_t> runnerGenCall(
        const chain::Address & registry,
        const std::string & connector_name,
        const std::uint32_t particles_count,
        const std::vector<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>> & dynamic_ri = {},
        const bool with_paths = false)
    {
        std::vector<std::uint8_t> call = chain::constructSelector(with_paths
            ? "genWithPaths(address,string,uint32,(uint32,uint32,uint32)[])"
            : "gen(address,string,uint32,(uint32,uint32,uint32)[])");
        const std::vector<std::uint8_t> arguments = pt::abi::encodeTuple({
            pt::abi::addressComponent(registry),
            pt::abi::stringComponent(connector_name),
            pt::abi::uintComponent(particles_count),
            pt::abi::Component{.dynamic = true, .data = evm::encodeAsArg(dynamic_ri)}});
        call.insert(call.end(), arguments.begin(), arguments.end());
        return call;
    }

    // Calldata of Runner.scalarPaths(registry, name).
    inline std::vector<std::uint8_t> runnerScalarPathsCall(const chain::Address & registry, const std::string & connector_name)
    {
        std::vector<std::uint8_t> call = chain::constructSelector("scalarPaths(address,string)");
        const std::vector<std::uint8_t> arguments = pt::abi::encodeTuple({
            pt::abi::addressComponent(registry),
            pt::abi::stringComponent(connector_name)});
        call.insert(call.end(), arguments.begin(), arguments.end());
        return call;
    }

    // The particles of connector `connector_name` of `registry`: Runner.genWithPaths run by `caller`
    // against `runner` on the local EVM. Runner.gen and Runner.scalarPaths must return its two
    // halves, so every caller also checks the three entry points agree.
    inline std::expected<std::vector<Particles>, std::string> generateParticles(
        asio::io_context & io_context,
        evm::EVM & evm_instance,
        const chain::Address & caller,
        const chain::Address & runner,
        const chain::Address & registry,
        const std::string & connector_name,
        const std::uint32_t particles_count,
        const std::vector<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t>> & dynamic_ri = {})
    {
        const auto run = [&](std::vector<std::uint8_t> call)
        {
            auto future = asio::co_spawn(
                io_context, evm_instance.execute(caller, runner, std::move(call), evm::DEFAULT_GAS_LIMIT, 0), asio::use_future);
            io_context.restart();
            io_context.run();
            return future.get();
        };
        const auto both = run(runnerGenCall(registry, connector_name, particles_count, dynamic_ri, true));
        if(!both) return std::unexpected(std::format("runner.genWithPaths failed: {}", both.error().kind));
        auto particles = pt::decodeParticles(*both);
        if(!particles) return std::unexpected(std::format("Failed to decode particles: {}", particles.error().kind));

        const auto values = run(runnerGenCall(registry, connector_name, particles_count, dynamic_ri));
        if(!values) return std::unexpected(std::format("runner.gen failed: {}", values.error().kind));
        const auto paths = run(runnerScalarPathsCall(registry, connector_name));
        if(!paths) return std::unexpected(std::format("runner.scalarPaths failed: {}", paths.error().kind));
        // gen's uint32[][] and scalarPaths' string[], as the two members of one tuple.
        const auto paths_offset = chain::readWordAsSizeT(paths->data(), paths->size(), 0);
        const auto values_offset = chain::readWordAsSizeT(values->data(), values->size(), 0);
        if(!paths_offset || !values_offset) return std::unexpected("gen or scalarPaths returned no array");
        std::vector<std::uint8_t> joined = pt::abi::uintComponent(64).data;
        const auto paths_head = pt::abi::uintComponent(64 + values->size() - *values_offset).data;
        joined.insert(joined.end(), paths_head.begin(), paths_head.end());
        joined.insert(joined.end(), values->begin() + static_cast<std::ptrdiff_t>(*values_offset), values->end());
        joined.insert(joined.end(), paths->begin() + static_cast<std::ptrdiff_t>(*paths_offset), paths->end());
        const auto separate = pt::decodeParticles(joined);
        if(!separate) return std::unexpected("gen and scalarPaths do not pair");
        if(separate->size() != particles->size()) return std::unexpected("gen and genWithPaths differ in scalar count");
        for(std::size_t i = 0; i < particles->size(); ++i)
        {
            if((*separate)[i].SerializeAsString() != (*particles)[i].SerializeAsString())
                return std::unexpected(std::format("gen/scalarPaths and genWithPaths differ at scalar {}", i));
        }
        return std::move(*particles);
    }
}
