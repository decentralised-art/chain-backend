add_module(NAME "Contracts"
    DEPENDENCIES
        "${PROJECT_PREFIX}::Native"
        "${PROJECT_PREFIX}::Async"
        "${PROJECT_PREFIX}::Server"
        "${PROJECT_PREFIX}::Storage"
        "${PROJECT_PREFIX}::HTTP"
        "${PROJECT_PREFIX}::Rpc"
        "${PROJECT_PREFIX}::Events"
        "${PROJECT_PREFIX}::Crypto"
        "${PROJECT_PREFIX}::Utils"
        "${PROJECT_PREFIX}::Chain"
        "${PROJECT_PREFIX}::Publish"
        "${PROJECT_PREFIX}::Parser"
        "${PROJECT_PREFIX}::PT"
        "${PROJECT_PREFIX}::EVM"
        "${PROJECT_PREFIX}::File"
        asio spdlog::spdlog secp256k1 evmc evmone nlohmann_json sqlite3
        absl::flat_hash_map pt_proto_gen
)

# team_ledger.hpp also exposes the SHA-256 header to consumers.
target_link_libraries(Contracts PUBLIC OpenSSL::Crypto)
