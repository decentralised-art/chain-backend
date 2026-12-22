include(ExternalProject)

find_package(Git REQUIRED)
execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${CMAKE_SOURCE_DIR}" ls-tree HEAD -- submodule/pt
                OUTPUT_VARIABLE PT_TREE_ENTRY OUTPUT_STRIP_TRAILING_WHITESPACE
                COMMAND_ERROR_IS_FATAL ANY)
if(NOT PT_TREE_ENTRY MATCHES "^160000 commit ([a-f0-9]+)\tsubmodule/pt$")
    message(FATAL_ERROR "Missing PT gitlink in this checkout")
endif()
set(PT_PIN "${CMAKE_MATCH_1}")

ExternalProject_Add(pt_download
    GIT_REPOSITORY https://github.com/decentralised-art/PT.git
    GIT_TAG "${PT_PIN}"
    PREFIX          "${PT_REPO_PREFIX}"
    SOURCE_DIR      "${PT_REPO_PREFIX}/src/pt_repo"
    SOURCE_SUBDIR   "solidity"
    CONFIGURE_COMMAND ""
    BUILD_COMMAND ""
    INSTALL_COMMAND ""
    LOG_DOWNLOAD ON
    EXCLUDE_FROM_ALL TRUE
)

set(PT_REPO_PREFIX "${PT_REPO_PREFIX}/src/pt_repo")
