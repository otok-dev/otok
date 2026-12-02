// Otok (c) Alexander A Pototskiy
// SPDX-License-Identifier: GPL-3.0-only WITH AdditionRef-otok-output-exception

#pragma once

#include <cstdint>
#include <filesystem>
#include <string_view>
#include <vector>

#include "otok/core/diagnostics.hpp"
#include "otok/core/tree_hash.hpp"

// Limits of a recipe directory (docs/formats/recipe-toml.md 15): text only, small, portable names.
namespace otok {

inline constexpr std::uint64_t recipe_tree_max_bytes = 1024 * 1024;
inline constexpr std::size_t recipe_tree_max_files = 256;
// the unpacked contents of the `*.xz` files of a recipe, all together
inline constexpr std::uint64_t recipe_tree_max_unpacked_bytes = 16 * 1024 * 1024;

// Whether a file of a recipe is compressed text, unpacked by otok.decompress (recipe-toml.md 15).
bool is_compressed_recipe_file(std::string_view path) noexcept;

// Checks the files of `dir` as listed by list_tree() (which already rejects symbolic links).
// `level` is error for `otok publish` and index CI, warning for local and git recipes.
void check_recipe_tree(std::filesystem::path const& dir, std::vector<tree_file> const& files, severity level, diagnostics& diags);

// Valid UTF-8 without NUL bytes.
bool is_text(std::string_view bytes) noexcept;

}
