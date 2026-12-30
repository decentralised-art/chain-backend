#pragma once

#include <expected>
#include <fstream>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <spdlog/spdlog.h>

namespace dcn::file
{
    std::optional<std::string> loadTextFile(std::filesystem::path path);

    std::optional<std::vector<std::byte>> loadBinaryFile(std::filesystem::path path);

    /// Replaces `path` with `bytes` so that a reader sees either the old or the new
    /// content, never a partial file, and the new content survives a crash once this
    /// returns: unique temporary file in the same directory, flushed to disk, renamed
    /// over the target, directory entry flushed where the platform supports it.
    std::expected<void, std::string> writeFileDurably(const std::filesystem::path & path, std::string_view bytes);

    /// Writes `bytes` to a unique temporary sibling of `path` (named `<file name>.<hex>.tmp`),
    /// flushed to disk, and returns it; `path` itself is untouched until `commitStagedFile`.
    std::expected<std::filesystem::path, std::string> stageFileDurably(const std::filesystem::path & path, std::string_view bytes);

    /// Renames a file from `stageFileDurably` over `path` and flushes the directory entry.
    /// The staged file is removed when the rename fails.
    std::expected<void, std::string> commitStagedFile(const std::filesystem::path & staged, const std::filesystem::path & path);
}