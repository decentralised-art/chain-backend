#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "entity.hpp"
#include "error.hpp"

namespace dcn::pt
{
    /// The most arguments a transformation or condition created on this server may take.
    constexpr std::uint32_t MAX_ENTITY_ARGS_COUNT = 64;

    /// The most bytes of function body a transformation or condition may be created with.
    constexpr std::size_t MAX_ENTITY_BODY_BYTES = 64 * 1024;

    /// A transformation or condition contract generated around a user-written function body.
    struct EntitySolidity
    {
        std::string code;
        /// Where the user-written body starts in `code`.
        std::size_t body_begin = 0;
        /// The body block of the designated function in `code`, from its `{` to one past its `}`.
        std::size_t block_begin = 0;
        std::size_t block_end = 0;
        /// The argument count the contract is constructed with.
        std::uint32_t args_count = 0;
    };

    /// Why `body` cannot be the body of a transformation or condition function, or nullopt.
    /// Refuses oversized bodies, control characters other than tab, CR and LF, and the
    /// Unicode direction controls that can make a body read differently from how it compiles.
    std::optional<std::string> checkEntityBodyText(std::string_view body);

    /// Why a transformation or condition cannot be built from `args_count` and `body`, or
    /// nullopt: `args_count` is at most MAX_ENTITY_ARGS_COUNT and `body` passes
    /// checkEntityBodyText.
    std::optional<std::string> checkEntityInput(std::uint32_t args_count, std::string_view body);

    /// The `identity` function of a generated transformation or condition named `name`: it returns
    /// abi.encode(kind, PT_ENTITY_VERSION, name, contentHash) from assembly, with the kind and the
    /// name's words as literals.
    std::string entityIdentityFunction(EntityKind kind, std::string_view name);

    /// Checks solc's compact syntax tree of `generated` against the template it was generated from:
    /// the template's pragma, import and contract, the contract's template bases and only its
    /// constructor, its generated `identity` and `getArgsCount`, and its designated function,
    /// whose body block spans exactly the template's braces. The user-written body is then the only user code, inside a view function.
    /// It must also read no `args[N]`, with N an integer literal, at or past its args_count:
    /// the base contract takes exactly args_count arguments, so such a read always reverts.
    ///
    /// @return CODE_OUTSIDE_BODY with what reaches outside the body, or INVALID_INPUT with the
    /// read past args_count, and where, relative to the body, on failure
    std::expected<void, PTDeployError> checkEntityContract(
        EntityKind kind,
        std::string_view name,
        const EntitySolidity & generated,
        const nlohmann::json & ast);
}
