// Otok (c) Alexander A Pototskiy
// SPDX-License-Identifier: GPL-3.0-only WITH AdditionRef-otok-output-exception

#pragma once

#include <filesystem>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "otok/builder/target.hpp"
#include "otok/core/error.hpp"

// The CMake packages of an output under the names projects find them by without otok, over its products, and the
// dependency provider answering find_package with them (otok-toml.md 4.12, docs/PLAN.md decision 127). The same on
// every target: the packages hold `otok::<product>` of otok-config.cmake, which the target writes.
namespace otok {

// The provider, read through CMAKE_PROJECT_TOP_LEVEL_INCLUDES, and the directory of the packages in the output.
inline constexpr char const* cmake_provider_file = "otok-provider.cmake";
inline constexpr char const* cmake_packages_dir = "cmake.d";

// The file of a package entry naming the targets its slices' CMake packages define (otok-toml.md 4.12): one per line.
inline constexpr char const* cmake_targets_file = "cmake-targets.txt";

// The file of the package entry of a tree naming its CMake packages (otok-toml.md 4.13): `<name> <directory in the tree>`
// per line.
inline constexpr char const* cmake_tree_packages_file = "cmake-packages.txt";

// A CMake package of a tree: its name and its directory, relative to the tree with `/`.
struct tree_cmake_package
{
    std::string name;
    std::string dir;
    bool operator==(tree_cmake_package const&) const = default;
};

// The CMake packages a tree installed (otok-toml.md 4.13): the directories under `lib*/cmake/` and `share/cmake/` holding
// `<name>Config.cmake` or `<name>-config.cmake`, in name order.
result<std::vector<tree_cmake_package>> cmake_packages_of_tree(std::filesystem::path const& tree);
std::string write_tree_packages(std::span<tree_cmake_package const> packages);
std::vector<tree_cmake_package> parse_tree_packages(std::string_view text);

// The targets with `::` a CMake file defines: `add_library(<name> … IMPORTED)` and `add_library(<name> ALIAS …)`.
std::vector<std::string> cmake_exported_targets(std::string_view text);

// Those of the `.cmake` files under a directory named `cmake` in `lib*/` and `share/` of a slice's prefix, in name
// order, once each.
result<std::vector<std::string>> cmake_exported_targets_of(std::filesystem::path const& prefix);

// The version a package gives: the library's up to its fourth numeric component; empty when it starts with no number.
std::string cmake_package_version(std::string_view version);

// The files of the output's packages and the provider: path relative to the output, with `/` → text. Refuses one
// package in two libraries (without regard to case) and one target in two packages. Patterns of `targets` are found among
// `output_package::cmake_exported`; one that finds none goes to `warnings`.
// Packages of trees (otok-toml.md 4.13) are answered from their trees, chosen by `arch_detect` (build_target::consumer_arch_detect).
result<std::map<std::string, std::string>> cmake_package_files(std::span<output_package const> packages, std::vector<std::string>* warnings = nullptr,
    std::string const& arch_detect = {});

// Writes them into the output `dir` (each only when it changes) and removes the other files of cmake.d.
result<void> write_cmake_packages(std::filesystem::path const& dir, std::span<output_package const> packages, std::vector<std::string>& warnings,
    std::string const& arch_detect = {});

}
