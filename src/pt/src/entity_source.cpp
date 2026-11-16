#include "entity_source.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <format>
#include <iterator>
#include <limits>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace dcn::pt
{
    namespace
    {
        using json = nlohmann::json;

        // "line L, column C" of a byte offset into a body, both counted from 1.
        std::string _position(const std::string_view body, const std::size_t offset)
        {
            std::size_t line = 1;
            std::size_t line_start = 0;
            for(std::size_t i = 0; i < offset && i < body.size(); ++i)
            {
                if(body[i] == '\n')
                {
                    ++line;
                    line_start = i + 1;
                }
            }
            return std::format("line {}, column {}", line, offset - line_start + 1);
        }

        // Length of a direction control starting at `text[i]`, 0 if none starts there:
        // U+061C, U+200E-U+200F, U+202A-U+202E and U+2066-U+2069 in UTF-8.
        std::size_t _directionControlLength(const std::string_view text, const std::size_t i)
        {
            const auto byte = [&](const std::size_t at) { return static_cast<unsigned char>(text[at]); };
            if(i + 1 < text.size() && byte(i) == 0xD8 && byte(i + 1) == 0x9C) return 2;
            if(i + 2 >= text.size() || byte(i) != 0xE2) return 0;
            const unsigned char second = byte(i + 1);
            const unsigned char third = byte(i + 2);
            if(second == 0x80 && (third == 0x8E || third == 0x8F || (third >= 0xAA && third <= 0xAE))) return 3;
            if(second == 0x81 && third >= 0xA6 && third <= 0xA9) return 3;
            return 0;
        }

        std::string_view _text(const json & node, const char * key)
        {
            const auto it = node.find(key);
            return it != node.end() && it->is_string() ? std::string_view(it->get_ref<const std::string &>()) : std::string_view{};
        }

        const json * _child(const json & node, const char * key)
        {
            const auto it = node.find(key);
            return it != node.end() ? &*it : nullptr;
        }

        // A node's `src`, "start:length:file", as its byte range in the generated code.
        std::optional<std::pair<std::size_t, std::size_t>> _span(const json & node)
        {
            const std::string_view src = _text(node, "src");
            std::size_t start = 0;
            std::size_t length = 0;
            const auto first = std::from_chars(src.data(), src.data() + src.size(), start);
            if(first.ec != std::errc{} || first.ptr == src.data() + src.size() || *first.ptr != ':') return std::nullopt;
            const auto second = std::from_chars(first.ptr + 1, src.data() + src.size(), length);
            if(second.ec != std::errc{}) return std::nullopt;
            return std::pair{start, length};
        }

        std::optional<std::size_t> _start(const json & node)
        {
            const auto span = _span(node);
            return span ? std::optional(span->first) : std::nullopt;
        }

        bool _isFunction(const json & node, const std::string_view kind)
        {
            return _text(node, "nodeType") == "FunctionDefinition" && _text(node, "kind") == kind;
        }

        std::optional<std::int64_t> _id(const json & node, const char * key)
        {
            const auto it = node.find(key);
            return it != node.end() && it->is_number_integer() ? std::optional(it->get<std::int64_t>()) : std::nullopt;
        }

        // The value of an integer literal as solc records it ("3", "0x03", "1_000"); UINT64_MAX
        // when it is too large, nullopt when it is written another way (e.g. "1e2").
        std::optional<std::uint64_t> _integerLiteral(const std::string_view text)
        {
            std::string digits;
            std::ranges::copy_if(text, std::back_inserter(digits), [](const char c) { return c != '_'; });
            const bool hex = digits.starts_with("0x");
            const std::string_view value = std::string_view(digits).substr(hex ? 2 : 0);
            std::uint64_t parsed = 0;
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed, hex ? 16 : 10);
            if(value.empty() || end != value.data() + value.size()) return std::nullopt;
            if(error == std::errc::result_out_of_range) return std::numeric_limits<std::uint64_t>::max();
            return error == std::errc{} ? std::optional(parsed) : std::nullopt;
        }
    }

    std::optional<std::string> checkEntityInput(const std::uint32_t args_count, const std::string_view body)
    {
        if(args_count > MAX_ENTITY_ARGS_COUNT)
        {
            return std::format("args_count must be at most {}", MAX_ENTITY_ARGS_COUNT);
        }
        return checkEntityBodyText(body);
    }

    std::optional<std::string> checkEntityBodyText(const std::string_view body)
    {
        if(body.size() > MAX_ENTITY_BODY_BYTES)
        {
            return std::format("the function body exceeds {} bytes", MAX_ENTITY_BODY_BYTES);
        }
        for(std::size_t i = 0; i < body.size(); ++i)
        {
            const auto byte = static_cast<unsigned char>(body[i]);
            const bool control = (byte < 0x20 && byte != '\t' && byte != '\n' && byte != '\r') || byte == 0x7F;
            if(control || _directionControlLength(body, i) != 0)
            {
                return std::format("the function body contains a control character at {}", _position(body, i));
            }
        }
        return std::nullopt;
    }

    std::expected<void, PTDeployError> checkEntityContract(
        const EntityKind kind,
        const std::string_view name,
        const EntitySolidity & generated,
        const std::string_view ast_json)
    {
        const auto refuse = [](std::string message)
        {
            return std::unexpected(PTDeployError{.kind = PTDeployError::Kind::CODE_OUTSIDE_BODY, .message = std::move(message)});
        };
        if(kind == EntityKind::CONNECTOR)
        {
            return refuse("connectors are generated without user code");
        }
        const std::string_view base = kind == EntityKind::TRANSFORMATION ? "TransformationBase" : "ConditionBase";
        const std::string_view function = kind == EntityKind::TRANSFORMATION ? "_runImpl" : "check";

        // The template closes the body with "\n}".
        const std::string_view code(generated.code);
        if(generated.body_begin > generated.block_end || generated.block_end < 2 || generated.block_end > code.size())
        {
            return refuse("the generated contract does not locate its function body");
        }
        const std::string_view body = code.substr(generated.body_begin, generated.block_end - 2 - generated.body_begin);

        // " at line L, column C" for an offset into `code` that lies in the body, else nothing.
        const auto at = [&](const std::optional<std::size_t> offset)
        {
            return offset && *offset >= generated.body_begin && *offset < generated.body_begin + body.size()
                ? std::format(" at {}", _position(body, *offset - generated.body_begin))
                : std::string{};
        };
        const auto outside = [&](const std::optional<std::size_t> offset)
        {
            return refuse("code outside the function body" + at(offset));
        };

        const json ast = json::parse(ast_json, nullptr, false);
        const json * units = ast.is_object() && _text(ast, "nodeType") == "SourceUnit" ? _child(ast, "nodes") : nullptr;
        if(!units || !units->is_array())
        {
            return refuse("the compiler produced no readable syntax tree");
        }

        constexpr std::array<std::string_view, 3> TEMPLATE_UNITS{"PragmaDirective", "ImportDirective", "ContractDefinition"};
        for(std::size_t i = 0; i < std::max(units->size(), TEMPLATE_UNITS.size()); ++i)
        {
            if(i >= units->size()) return outside(std::nullopt);
            if(i >= TEMPLATE_UNITS.size() || _text((*units)[i], "nodeType") != TEMPLATE_UNITS[i])
            {
                return outside(_start((*units)[i]));
            }
        }

        const json & contract = (*units)[2];
        const json * abstract = _child(contract, "abstract");
        if(_text(contract, "name") != name || _text(contract, "contractKind") != "contract"
           || (abstract && abstract->is_boolean() && abstract->get<bool>()))
        {
            return outside(_start(contract));
        }

        const json * bases = _child(contract, "baseContracts");
        if(!bases || !bases->is_array() || bases->size() != 1)
        {
            return outside(bases && bases->is_array() && bases->size() > 1 ? _start((*bases)[1]) : _start(contract));
        }
        const json * base_name = _child((*bases)[0], "baseName");
        const json * base_arguments = _child((*bases)[0], "arguments");
        if(!base_name || _text(*base_name, "name") != base || (base_arguments && !base_arguments->is_null()))
        {
            return outside(_start((*bases)[0]));
        }

        const json * members = _child(contract, "nodes");
        if(!members || !members->is_array())
        {
            return outside(_start(contract));
        }
        for(std::size_t i = 0; i < std::max<std::size_t>(members->size(), 2); ++i)
        {
            if(i >= members->size()) return outside(std::nullopt);
            const json & member = (*members)[i];
            const bool expected = i == 0
                ? _isFunction(member, "constructor")
                : i == 1 && _isFunction(member, "function") && _text(member, "name") == function
                    && _text(member, "stateMutability") == "view";
            if(!expected) return outside(_start(member));
        }

        // An escape that solc still accepts ends the body block at the user's brace.
        const json * block = _child((*members)[1], "body");
        const auto block_span = block ? _span(*block) : std::nullopt;
        if(!block_span || block_span->first != generated.block_begin
           || block_span->second != generated.block_end - generated.block_begin)
        {
            return outside(block_span && block_span->second > 0
                ? std::optional(block_span->first + block_span->second - 1)
                : std::nullopt);
        }

        // The template names the argument array parameter `args`.
        std::optional<std::int64_t> args_id;
        const json * parameters = _child((*members)[1], "parameters");
        const json * parameter_list = parameters ? _child(*parameters, "parameters") : nullptr;
        if(parameter_list && parameter_list->is_array())
        {
            for(const auto & parameter : *parameter_list)
            {
                if(_text(parameter, "name") == "args") args_id = _id(parameter, "id");
            }
        }
        if(!args_id)
        {
            return outside(std::nullopt);
        }

        // Iterative: solc bounds the nesting of an expression, but not to a depth safe to
        // recurse over here.
        std::vector<const json *> pending{block};
        while(!pending.empty())
        {
            const json & node = *pending.back();
            pending.pop_back();
            if(node.is_object() && _text(node, "nodeType") == "IndexAccess")
            {
                const json * array = _child(node, "baseExpression");
                const json * index = _child(node, "indexExpression");
                const json * subdenomination = index ? _child(*index, "subdenomination") : nullptr;
                if(array && index && _text(*array, "nodeType") == "Identifier"
                   && _id(*array, "referencedDeclaration") == args_id
                   && _text(*index, "nodeType") == "Literal" && _text(*index, "kind") == "number"
                   && (!subdenomination || subdenomination->is_null()))
                {
                    const auto value = _integerLiteral(_text(*index, "value"));
                    if(value && *value >= generated.args_count)
                    {
                        return std::unexpected(PTDeployError{
                            .kind = PTDeployError::Kind::INVALID_INPUT,
                            .message = std::format("args[{}]{} reads past args_count {}",
                                _text(*index, "value"), at(_start(node)), generated.args_count)});
                    }
                }
            }
            if(node.is_structured())
            {
                for(const auto & child : node)
                {
                    if(child.is_structured()) pending.push_back(&child);
                }
            }
        }
        return {};
    }
}
