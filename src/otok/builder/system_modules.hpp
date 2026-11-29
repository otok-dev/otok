// Otok (c) Alexander A Pototskiy
// SPDX-License-Identifier: GPL-3.0-only WITH AdditionRef-otok-output-exception

#pragma once

#include <filesystem>
#include <expected>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "otok/core/error.hpp"

// What a build takes of the build machine's own system: the pkg-config modules of a recipe's [system], as the machine's
// pkg-config answers for them (recipe-toml.md 3.3, docs/PLAN.md decision 155).
namespace otok {

// What one run of pkg-config gave: its exit code and its standard output.
struct pkg_config_output
{
    int code = 0;
    std::string output;
};

// Runs the machine's pkg-config with `arguments`; an error when it cannot be run (there is none). Tests replace it.
using pkg_config_runner = std::function<result<pkg_config_output>(std::vector<std::string> const& arguments)>;

// The machine's pkg-config: `pkg-config`, else `pkgconf`, of the system's directories, run with a PATH of those and the
// pkg-config variables of `env` (PKG_CONFIG_PATH, PKG_CONFIG_LIBDIR, PKG_CONFIG_SYSROOT_DIR, …), which say where the
// machine's modules are; one that fails to run when there is none.
pkg_config_runner machine_pkg_config(std::function<std::optional<std::string>(std::string const&)> const& env);

struct system_module
{
    std::string name;
    std::string version;            // `--modversion`
    std::filesystem::path file;     // its .pc file
};

// The modules a slice takes: those of [system] whose `when` holds and those they require (Requires, and Requires.private
// those the machine has), sorted by name, and the libraries they link (each `-l` of their `Libs`).
struct system_modules
{
    std::vector<system_module> modules;
    std::vector<std::string> libraries;
};

// Why the modules are not there: those the machine lacks, or why pkg-config could not be asked.
struct system_lack
{
    std::vector<std::string> missing;
    std::string failure;
};

// The machine's pkg-config, asked once for each question by every slice of every build (thread-safe).
class system_pkg_config
{
public:
    explicit system_pkg_config(pkg_config_runner run);

    std::expected<system_modules, system_lack> ask(std::vector<std::string> const& modules);

private:
    result<pkg_config_output> run(std::vector<std::string> const& arguments);

    pkg_config_runner run_;
    std::mutex mutex_;
    std::map<std::vector<std::string>, result<pkg_config_output>> outputs_;
};

// The distributions of an os-release file (os-release(5)): its ID, then the words of its ID_LIKE.
std::vector<std::string> os_release_distributions(std::string_view text);

// The text of the machine's os-release (/etc/os-release, else /usr/lib/os-release); empty without one.
std::string read_os_release();

}
