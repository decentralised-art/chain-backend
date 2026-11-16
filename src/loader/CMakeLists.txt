include("${PROJECT_SOURCE_DIR}/cmake/add_module.cmake")

add_module(NAME "Loader"
    DEPENDENCIES

    "${PROJECT_PREFIX}::Native"
    "${PROJECT_PREFIX}::Async"
    "${PROJECT_PREFIX}::Utils"
    "${PROJECT_PREFIX}::PT"
    "${PROJECT_PREFIX}::Utils"
    "${PROJECT_PREFIX}::EVM"
    "${PROJECT_PREFIX}::Parser"
    "${PROJECT_PREFIX}::Registry"
    "${PROJECT_PREFIX}::Storage"
    "${PROJECT_PREFIX}::File"
    "${PROJECT_PREFIX}::Crypto"
    "${PROJECT_PREFIX}::Chain"

    spdlog::spdlog
    asio
    evmc
    evmone
    nlohmann_json
)
