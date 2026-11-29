// Otok (c) Alexander A Pototskiy
// SPDX-License-Identifier: GPL-3.0-only WITH AdditionRef-otok-output-exception

#include "otok/builder/system_modules.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <set>

#include "otok/core/fs.hpp"
#include "otok/core/process.hpp"

namespace otok {

namespace fs = std::filesystem;

namespace {

// The words of a text: runs of what is not a space.
std::vector<std::string> words_of(std::string_view text)
{
    std::vector<std::string> out;
    std::size_t at = 0;
    while (at < text.size()) {
        while (at < text.size() && std::isspace(static_cast<unsigned char>(text[at]))) ++at;
        std::size_t const end = std::find_if(text.begin() + static_cast<std::ptrdiff_t>(at), text.end(),
            [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; }) - text.begin();
        if (end > at) out.emplace_back(text.substr(at, end - at));
        at = end;
    }
    return out;
}

// The modules of `--print-requires`: the name at the start of each line ("xau", "xcb >= 1.9.1").
std::vector<std::string> required_in(std::string_view output)
{
    std::vector<std::string> out;
    std::size_t at = 0;
    while (at < output.size()) {
        std::size_t const end = std::min(output.find('\n', at), output.size());
        std::string_view line = output.substr(at, end - at);
        at = end + 1;
        std::size_t const start = line.find_first_not_of(" \t\r");
        if (start == std::string_view::npos) continue;
        line = line.substr(start);
        std::size_t const stop = line.find_first_of(" \t\r<>=!");
        out.emplace_back(line.substr(0, stop));
    }
    return out;
}

std::string trimmed(std::string_view s)
{
    std::size_t const start = s.find_first_not_of(" \t\r\n");
    if (start == std::string_view::npos) return {};
    return std::string{s.substr(start, s.find_last_not_of(" \t\r\n") - start + 1)};
}

}

pkg_config_runner machine_pkg_config(std::function<std::optional<std::string>(std::string const&)> const& env)
{
    // the system's own directories, as the slices' PATH has them (build-lua-api.md 5)
    std::string const path = "/usr/bin:/bin:/usr/local/bin";
    fs::path program;
    std::error_code ec;
    for (char const* name : {"pkg-config", "pkgconf"}) {
        for (char const* dir : {"/usr/bin", "/bin", "/usr/local/bin"}) {
            fs::path const candidate = fs::path{dir} / name;
            if (fs::is_regular_file(candidate, ec)) {
                program = candidate;
                break;
            }
        }
        if (!program.empty()) break;
    }
    env_vars vars{{"PATH", path}};
    for (char const* name : {"PKG_CONFIG_PATH", "PKG_CONFIG_LIBDIR", "PKG_CONFIG_SYSROOT_DIR", "PKG_CONFIG_SYSTEM_INCLUDE_PATH",
             "PKG_CONFIG_SYSTEM_LIBRARY_PATH"}) {
        if (auto value = env(name)) vars[name] = *value;
    }
    return [program, vars](std::vector<std::string> const& arguments) -> result<pkg_config_output> {
        if (program.empty()) return fail("the build machine has no pkg-config (neither pkg-config nor pkgconf in /usr/bin, /bin, /usr/local/bin)");
        static std::atomic<unsigned> counter{0};
        std::error_code tmp_ec;
        fs::path const tmp = fs::temp_directory_path(tmp_ec);
        fs::path const log = tmp / ("otok-pkg-config-" + std::to_string(current_process_id()) + "-" + std::to_string(counter++) + ".txt");
        std::vector<std::string> argv{path_to_utf8(program)};
        argv.insert(argv.end(), arguments.begin(), arguments.end());
        auto exit = run_process({std::move(argv), vars, tmp, log, true});
        std::error_code remove_ec;
        fs::remove(log, remove_ec);
        if (!exit) return std::unexpected{exit.error()};
        if (exit->signal != 0) return fail("'" + path_to_utf8(program) + "' " + describe_exit(*exit));
        return pkg_config_output{exit->code, exit->output};
    };
}

system_pkg_config::system_pkg_config(pkg_config_runner run) : run_{std::move(run)} {}

result<pkg_config_output> system_pkg_config::run(std::vector<std::string> const& arguments)
{
    {
        std::lock_guard lock{mutex_};
        if (auto it = outputs_.find(arguments); it != outputs_.end()) return it->second;
    }
    auto output = run_(arguments);
    std::lock_guard lock{mutex_};
    return outputs_.emplace(arguments, std::move(output)).first->second;
}

std::expected<system_modules, system_lack> system_pkg_config::ask(std::vector<std::string> const& modules)
{
    system_lack lack;
    auto const failed = [&](std::string message) {
        lack.failure = std::move(message);
        return std::unexpected{lack};
    };
    // there: pkg-config knows its version (--exists also asks for every module of Requires.private, which a dynamic build
    // never needs and a distribution may leave out: Ubuntu's cups.pc names gnutls and avahi-client)
    auto const version_of = [&](std::string const& m) -> result<std::optional<std::string>> {
        auto version = run({"--modversion", m});
        if (!version) return std::unexpected{version.error()};
        if (version->code != 0) return std::optional<std::string>{};
        return std::optional<std::string>{trimmed(version->output)};
    };
    std::map<std::string, std::string> versions;
    for (std::string const& m : modules) {
        auto version = version_of(m);
        if (!version) return failed(version.error().message);
        if (*version) versions.emplace(m, **version);
        else lack.missing.push_back(m);
    }
    if (!lack.missing.empty()) return std::unexpected{lack};

    // those they require: Requires to their ends, each one needed; Requires.private those the machine has
    std::vector<std::string> pending = modules;
    std::set<std::string> visited;
    while (!pending.empty()) {
        std::string const m = std::move(pending.back());
        pending.pop_back();
        if (!visited.insert(m).second) continue;
        for (char const* question : {"--print-requires", "--print-requires-private"}) {
            bool const needed = std::string_view{question} == "--print-requires";
            auto required = run({question, m});
            if (!required) return failed(required.error().message);
            if (required->code != 0) continue;
            for (std::string& r : required_in(required->output)) {
                if (!versions.contains(r)) {
                    auto version = version_of(r);
                    if (!version) return failed(version.error().message);
                    if (!*version) {
                        if (needed && std::ranges::find(lack.missing, r) == lack.missing.end()) lack.missing.push_back(r);
                        continue;
                    }
                    versions.emplace(r, **version);
                }
                pending.push_back(std::move(r));
            }
        }
    }
    if (!lack.missing.empty()) return std::unexpected{lack};
    system_modules out;
    for (auto const& [m, version] : versions) {
        auto dir = run({"--variable=pcfiledir", m});
        if (!dir) return failed(dir.error().message);
        fs::path const file = path_from_utf8(trimmed(dir->output)) / path_from_utf8(m + ".pc");
        std::error_code ec;
        if (dir->code != 0 || !fs::is_regular_file(file, ec)) {
            return failed("pkg-config names no file of the module " + m + " ('" + path_to_utf8(file) + "')");
        }
        out.modules.push_back({m, version, file});
        // the libraries it links: each -l of its Libs (--libs-only-l asks for Requires.private too)
        std::string const text = read_file(file).value_or("");
        std::size_t at = 0;
        while (at < text.size()) {
            std::size_t const end = std::min(text.find('\n', at), text.size());
            std::string_view const line = std::string_view{text}.substr(at, end - at);
            at = end + 1;
            if (!line.starts_with("Libs:")) continue;
            for (std::string const& word : words_of(line.substr(5))) {
                if (word.starts_with("-l") && word.size() > 2 && std::ranges::find(out.libraries, word.substr(2)) == out.libraries.end()) {
                    out.libraries.push_back(word.substr(2));
                }
            }
        }
    }
    return out;
}

std::vector<std::string> os_release_distributions(std::string_view text)
{
    std::string id;
    std::vector<std::string> like;
    std::size_t at = 0;
    while (at < text.size()) {
        std::size_t const end = std::min(text.find('\n', at), text.size());
        std::string line = trimmed(text.substr(at, end - at));
        at = end + 1;
        std::size_t const eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string const name = line.substr(0, eq);
        std::string value = line.substr(eq + 1);
        if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'') && value.back() == value.front()) value = value.substr(1, value.size() - 2);
        if (name == "ID") id = value;
        else if (name == "ID_LIKE") like = words_of(value);
    }
    std::vector<std::string> out;
    if (!id.empty()) out.push_back(id);
    for (std::string& l : like) {
        if (std::ranges::find(out, l) == out.end()) out.push_back(std::move(l));
    }
    return out;
}

std::string read_os_release()
{
    for (char const* file : {"/etc/os-release", "/usr/lib/os-release"}) {
        if (auto text = read_file(fs::path{file})) return *text;
    }
    return {};
}

}
